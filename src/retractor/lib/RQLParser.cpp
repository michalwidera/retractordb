#include "RQLParser.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <format>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <spdlog/sinks/basic_file_sink.h>  // support for basic file logging
#include <spdlog/spdlog.h>
#include <boost/lexical_cast.hpp>
#include <boost/multiprecision/cpp_int.hpp>

// please note that the order of includes is important here

#include ".antlr/RQLBaseListener.h"
#include ".antlr/RQLLexer.h"
#include ".antlr/RQLParser.h"
#include "antlr4-runtime/antlr4-runtime.h"
#include "compiler.hpp"  // kInternalCompilerError - status bledu wewnetrznego
#include "constants.hpp"
#include "exprSimplify.hpp"
#include "qTree.hpp"
#include "rdb/accessorFactory.hpp"
#include "rdb/convertTypes.hpp"
#include "rdb/sizeLimits.hpp"
#include "rqlFunctions.hpp"

using namespace antlrcpp;
using namespace antlr4;

namespace {
constexpr size_t kAgseWindowSignChildIndex = 5;
constexpr int kDecimalBase                 = 10;

/// Blad skladni RQL: przerywa parsowanie, zamiast konczyc proces.
///
/// Do 2026-09-05 oba listenery bledow wolaly exit(EPERM). W procesie serwera oznaczalo to
/// smierc xretractora przy KAZDYM blednym zapytaniu ad-hoc - `xqry -a "ml"` wystarczalo.
///
/// Sam powrot z listenera nie zalatwia sprawy: ANTLR wchodzi wtedy w odzyskiwanie i wola
/// dalej callbacki ParserListenera na kalekich kontekstach, gdzie np. ctx->ID() jest nullem.
/// Rzut wychodzi z prog() przez generowany kod, bo ten lapie wylacznie RecognitionException.
/// @requirements-exempt RQLSyntaxError: Nosnik komunikatu bledu skladni RQL; bez logiki parsera.
struct RQLSyntaxError {
  std::string message;
};

/// Zlamany niezmiennik listenera (abortInternal). Rzucany tylko WEWNATRZ tego pliku i lapany w
/// parserRQLString() - tak jak RQLSyntaxError NIE dziedziczy po antlr4::RecognitionException,
/// bo wygenerowany kod parsera lapie ten typ i polknalby rzut w odzyskiwaniu po bledzie.
/// @requirements-exempt RQLInternalError: Nosnik komunikatu bledu wewnetrznego parsera; bez wlasnej obslugi bledu.
struct RQLInternalError {
  std::string message;
};

/// Gorne ograniczenie dlugosci komunikatu wracajacego do klienta.
///
/// Komunikat idzie do odpowiedzi serwera, a ta do slotu o stalym rozmiarze
/// (ipc::kResponseSlotDataSize). Lista `expecting {...}` przy blednym poczatku instrukcji
/// wylicza kilkadziesiat tokenow; odpowiedz dluzsza od slotu klient dostaje jako blad
/// "response too large" zamiast diagnostyki.
constexpr size_t kMaxSyntaxErrorMessage = 300;

/// Nazwa agregatu zlozona do malych liter. Lekser dopuszcza dwie pisownie ('MIN'|'min'),
/// wiec ASCII wystarcza.
std::string lowercased(std::string text) {
  std::ranges::transform(text, text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return text;
}

/// Zamrozona regula przestarzalego `DECLARE ... FILE` (#346). To ta sama regula, ktora do tej
/// zmiany wybierala akcesor w query::descriptorStorage(), rozszerzona wylacznie o rozdzial
/// pliku binarnego i urzadzenia. Wiersze po kolei: `.txt` w DOWOLNYM miejscu sciezki i bez
/// wzgledu na wielkosc liter - TEXTFILE; poczatek `/dev/` - DEVICE; kazda inna - BINFILE.
///
/// NIE ZMIENIAC. Seria pomiarowa artykulu i korpus H9 uruchamiaja te same teksty planow po obu
/// stronach tej granicy, a regula daje dla nich dokladnie dawne zachowanie. Nowe plany pisza
/// jawne slowo; usuniecie tej formy to #349.
sourceKind resolveDeprecatedFile(const std::string &path) {
  if (lowercased(path).find(".txt") != std::string::npos) return sourceKind::textFile;
  if (path.starts_with("/dev/")) return sourceKind::device;
  return sourceKind::binFile;
}

/// Zdejmuje ParserListenera i rzuca RQLSyntaxError.
///
/// Zdjecie listenera jest warunkiem KONIECZNYM, nie porzadkami: samo rozwijanie stosu
/// przechodzi przez `finally` generowanego kodu (antlrcpp::FinalAction), ktore wola
/// exitRule(), a to wola exitDeclare()/exitSelect()/... na kontekscie zatrzymanym w polowie
/// budowy. Pierwsza wersja tej naprawy padala tam w exitDeclare() na `ctx->ID()` rownym
/// nullptr - czyli segfaultem zamiast exit(EPERM), bez zadnej poprawy.
/// Po removeParseListeners() petla triggerExitRuleEvent() chodzi po pustej liscie.
///
/// Listener bledow leksera dostaje ten sam parser, bo blad leksera rozwija stos przez
/// dokladnie te same `finally` - token pobiera sie w srodku reguly parsera.
[[noreturn]] void abortParse(antlr4::Parser &parser, size_t firstLine, size_t line, size_t charPositionInLine,
                             const std::string &msg, Token *offendingSymbol, std::string_view sourceFile) {
  // Lekser i parser licza wiersze wewnatrz PRZEKAZANEGO tekstu, a ten bywa pojedyncza
  // instrukcja wyjeta z pliku planu przez readLogicalLines. firstLine przesuwa numer z
  // powrotem na wiersz pliku - bez tego kazda odmowa wskazywala wiersz 1, niezaleznie od
  // tego, w ktorym miejscu planu stoi blad.
  const size_t sourceLine = firstLine + line - 1;

  // Tekst obrazajacego tokenu, a nie jego adres. Listener leksera podaje tu nullptr, bo blad
  // powstaje, zanim token zostanie zbudowany.
  const std::string offendingText = (offendingSymbol != nullptr) ? offendingSymbol->getText() : std::string("<unknown>");

  // Komunikat MUSI byc jednowierszowy: wraca do klienta jako wartosc ptree w formacie `info`,
  // ktory znaki nowej linii escape'uje - wielowierszowiec dojechalby jako jeden ciag z
  // widocznymi `\n`.
  std::string message = "line " + std::to_string(sourceLine) + ":" + std::to_string(charPositionInLine) + " " + msg;
  std::ranges::replace_if(message, [](char c) { return c == '\n' || c == '\r'; }, ' ');
  if (message.size() > kMaxSyntaxErrorMessage) message.resize(kMaxSyntaxErrorMessage);

  // Wydruk na stderr ZOSTAJE obok statusu: w trybie uslugowym stderr to journald, czyli
  // jedyny slad po stronie serwera. Tak samo robi sciezka semantyczna (reportSemanticError).
  // Tu idzie msg nieprzyciety - ograniczenie dotyczy wylacznie drogi przez pamiec dzielona.
  std::cerr << "Syntax error @Rql" << '\n';
  std::cerr << "line:" << sourceLine << ":" << charPositionInLine << " at " << offendingText << '\n';
  std::cerr << "msg:" << msg << '\n';
  if (sourceFile.empty())
    SPDLOG_ERROR("Parser: {}", message);
  else
    SPDLOG_ERROR("Parser: {}: {}", sourceFile, message);

  parser.removeParseListeners();
  throw RQLSyntaxError{std::move(message)};
}

/// Wartosc literalu liczbowego albo nullopt, gdy nie miesci sie w typie T.
///
/// Wyjatek NIE MOZE wyjsc z metody exit* listenera: te biegna z destruktora
/// antlrcpp::FinalAction w generowanym parserze, ktory jest noexcept, wiec kazdy rzut konczy
/// sie tam std::terminate. Do 2026-09-25 `xqry -a` z literalem 99999999999 konczyl tak
/// dzialajacy serwer (#306). Tokeny DECIMAL i FLOAT nie maja ograniczenia dlugosci, wiec
/// std::out_of_range jest osiagalny z tekstu RQL; std::invalid_argument - nie, lekser
/// przepuszcza tu wylacznie cyfry i kropke.
///
/// Zachowujemy dotychczasowa konwersje literalow przez std::stoi/stof/stod; helper dodaje
/// jedynie obsluge std::out_of_range. FLOAT nadal jest odczytywany przez stof, DOUBLE przez stod.
/// Zmiennoprzecinkowe std::from_chars jest juz uzywane w convertTypes.cc.
template <typename T>
std::optional<T> parseLiteral(const std::string &text) {
  try {
    if constexpr (std::is_same_v<T, float>)
      return std::stof(text);
    else if constexpr (std::is_same_v<T, double>)
      return std::stod(text);
    else
      return std::stoi(text);
  } catch (const std::out_of_range &) {
    return std::nullopt;
  }
}

/// Liczba z cyfr dziesietnych - petla, nie konstruktor cpp_int z napisu, bo ten czyta `0..` jako
/// liczbe osemkowa, a literal RQL moze miec zera wiodace.
boost::multiprecision::cpp_int decimalDigits(const std::string_view digits) {
  boost::multiprecision::cpp_int value = 0;
  for (const char digit : digits)
    value = value * kDecimalBase + (digit - '0');
  return value;
}

/// Literal jako wartosc typu zmiennej (#546, H3) albo nullopt, gdy wartosci w tym typie nie ma.
/// Wejscie to wpis deklaracji albo stalej LET, czyli tekst ze znakiem, a dla ulamka licznik
/// i mianownik - nigdy wartosc tokenu PUSH_VAL, ktora jest juz float.
///
/// Do INTEGER, UINT i RATIONAL tylko dokladnie: wartosc wymierna liczona jest z tekstu bez
/// ograniczenia dlugosci i skracana, wiec `0.25` daje 1/4, `4/2` i `2.0` daja 2, a `2.5` w typie
/// calkowitym i `0.123456789012` w RATIONAL (mianownik poza int) nie maja wartosci. Do FLOAT
/// i DOUBLE z zaokragleniem, jak literal dziesietny w wyrazeniu.
std::optional<rdb::descFldVT> convertLiteral(const RqlConstant &literal, const rdb::descFld type) {
  if (type == rdb::FLOAT || type == rdb::DOUBLE) {
    if (literal.kind == RqlConstant::Kind::fraction) {
      const double value = static_cast<double>(literal.nom) / literal.den;
      if (type == rdb::DOUBLE) return value;
      return static_cast<float>(value);
    }
    if (type == rdb::DOUBLE) {
      if (const auto value = parseLiteral<double>(literal.text)) return *value;
      return std::nullopt;
    }
    if (const auto value = parseLiteral<float>(literal.text)) return *value;
    return std::nullopt;
  }

  using boost::multiprecision::cpp_int;
  cpp_int nom = literal.nom;
  cpp_int den = literal.den;
  if (literal.kind != RqlConstant::Kind::fraction) {
    std::string_view text(literal.text);
    const bool negative = text.starts_with('-');
    if (negative) text.remove_prefix(1);
    const auto dot                  = text.find('.');
    const std::string_view fraction = dot == std::string_view::npos ? std::string_view() : text.substr(dot + 1);
    cpp_int scale                   = 1;
    for (size_t digit = 0; digit < fraction.size(); ++digit)
      scale *= kDecimalBase;
    nom = decimalDigits(text.substr(0, dot)) * scale + decimalDigits(fraction);
    den = scale;
    if (negative) nom = -nom;
  }
  // Skraca cpp_rational, nie gcd(): gcd() i pow() nad cpp_int z szablonami wyrazen zwracaja wyrazenie
  // z referencja do tymczasowego funktora, co clang-analyzer zglasza jako StackAddressEscape w Boost.
  const boost::multiprecision::cpp_rational reduced(nom, den);
  nom = numerator(reduced);
  den = denominator(reduced);

  const auto fits = [](const cpp_int &value, const auto lowest, const auto highest) {
    return value >= cpp_int(lowest) && value <= cpp_int(highest);
  };
  constexpr int kIntMin = std::numeric_limits<int>::min();
  constexpr int kIntMax = std::numeric_limits<int>::max();
  switch (type) {
    case rdb::INTEGER:
      if (den == 1 && fits(nom, kIntMin, kIntMax)) return static_cast<int>(nom);
      break;
    case rdb::UINT:
      if (den == 1 && fits(nom, 0U, std::numeric_limits<unsigned>::max())) return static_cast<unsigned>(nom);
      break;
    case rdb::RATIONAL:
      if (fits(nom, kIntMin, kIntMax) && fits(den, 1, kIntMax))
        return boost::rational<int>(static_cast<int>(nom), static_cast<int>(den));
      break;
    default:
      break;
  }
  return std::nullopt;
}

/// Wpis literalu z przeciwnym znakiem - wejscie convertLiteral dla `-?NAZWA` (#546 O3, #547 L4).
RqlConstant negatedLiteral(RqlConstant literal) {
  literal.text = literal.text.starts_with('-') ? literal.text.substr(1) : "-" + literal.text;
  literal.nom  = -literal.nom;
  return literal;
}
}  // namespace

// https://stackoverflow.com/questions/44515370/how-to-override-error-reporting-in-c-target-of-antlr4

/// @requirements-exempt LexerErrorListener: Adapter callbacku syntaxError z interfejsu listenera ANTLR4.
class LexerErrorListener : public BaseErrorListener {
 public:
  LexerErrorListener(antlr4::Parser &parser, size_t firstLine, std::string_view sourceFile)
      : parser_(parser),
        firstLine_(firstLine),
        sourceFile_(sourceFile) {}
  void syntaxError(Recognizer *recognizer, Token *offendingSymbol, size_t line, size_t charPositionInLine,
                   const std::string &msg, std::exception_ptr e) override {
    abortParse(parser_, firstLine_, line, charPositionInLine, msg, offendingSymbol, sourceFile_);
  }

 private:
  antlr4::Parser &parser_;
  size_t firstLine_;
  std::string_view sourceFile_;
};

/// @requirements-exempt ParserErrorListener: Adapter callbacku syntaxError z interfejsu listenera ANTLR4.
class ParserErrorListener : public BaseErrorListener {
 public:
  ParserErrorListener(antlr4::Parser &parser, size_t firstLine, std::string_view sourceFile)
      : parser_(parser),
        firstLine_(firstLine),
        sourceFile_(sourceFile) {}
  void syntaxError(Recognizer *recognizer, Token *offendingSymbol, size_t line, size_t charPositionInLine,
                   const std::string &msg, std::exception_ptr e) override {
    abortParse(parser_, firstLine_, line, charPositionInLine, msg, offendingSymbol, sourceFile_);
  }

 private:
  antlr4::Parser &parser_;
  size_t firstLine_;
  std::string_view sourceFile_;
};

/* Iterator - each new field gets new fieldCount number */
int fieldCount = 0;

/// @requirements-exempt ParserListener: Implementacja callbackow RQLBaseListener generowanych przez ANTLR4.
class ParserListener : public RQLBaseListener {
  qTree &coreInstance;

  /* Wiersz pliku planu, na ktorym stoi parsowana porcja - jak w ParserErrorListener */
  size_t firstLine_;

  /// Parser, wylacznie po to, zeby abortInternal() mogl zdjac listenery przed rzutem.
  /// Listenery bledow trzymaja go z tego samego powodu - patrz abortParse().
  antlr4::Parser &parser_;

  /// Stale LET planu (#440). Nalezy do wolajacego, bo plan przychodzi po jednej instrukcji.
  RqlConstants &constants_;

  /* Helper variable required for rational numbers processing */
  boost::rational<int> rationalResult;

  /// Wartosc klauzuli TIMEOUT biezacej deklaracji (#347), osobno od rationalResult: ta sama
  /// deklaracja ma dwa rational_se, a exitDeclare czyta rationalResult jako interwal. Puste, gdy
  /// klauzuli nie ma albo literal zostal odrzucony; exitDeclare zuzywa wartosc i ja kasuje.
  std::optional<boost::rational<int>> timeoutResult;

  /* Helper variable required to build query or declaration */
  query qry;

  /* sequence of tokens - same variable for stream and field program*/
  std::list<token> program;

  /* Type of field */
  rdb::descFld fType = rdb::BYTE;

  /* Filed type */
  int fTypeSize = 1;

  /* Type of field - eq.1-atomic, >1 - array */
  int fTypeSizeArray = 1;

  /** Rule command support */
  std::list<token> ruleCondition;
  long int dump_left;
  long int dump_right;
  size_t dump_retention;
  std::string systemCommand;
  size_t setTarget{0};
  std::list<token> setValue;
  std::string setPosition;
  /// Ustawia ja akcja reguly. Odmowa w exitSetpart() wraca bez akcji, a buildRule() i tak czyta
  /// to pole - stad wartosc poczatkowa.
  rule::actionType actionType{rule::UNKNOWN_ACTION};

  void recpToken(command_id id) { program.emplace_back(id); };

  template <typename T>
  void recpToken(command_id id, T arg1) {
    program.push_back(token(id, std::move(arg1)));
  };

  /// Pierwszy blad semantyczny calego przebiegu - czyli taki, ktorego gramatyka nie lapie,
  /// a ktory mimo to unieważnia zapytanie (regula na nieistniejacym strumieniu, na deklaracji,
  /// powtorzona nazwa reguly). Do 2026-09-05 kazdy z tych przypadkow konczyl sie abort() albo
  /// cisza; w procesie serwera pierwsze znaczylo smierc xretractora z powodu bledu w cudzym
  /// zapytaniu ad-hoc, drugie - odpowiedz "OK" na polecenie, ktore nie zrobilo nic.
  /// Rozstrzyga blad pierwszy: dalsze sa juz tylko jego nastepstwami.
  std::string semanticError_;

  /// Liczba, literal albo stala na poczatku prawej strony SET (#546, O3) moze byc cala ta strona,
  /// a wtedy jej wlasna odmowa (ulamek w wyrazeniu, zakres INTEGER/FLOAT) nie obowiazuje, bo wartosc
  /// konwertuje exitSetpart do typu zmiennej. Rozstrzygnac tego w lisciu sie nie da: listener biegnie
  /// w trakcie parsowania, a regula lewostronnie rekurencyjna wola wyjscie liscia `5` ZANIM przepnie
  /// go pod `5 * x`, wiec rodzic liscia wyglada w obu przypadkach tak samo. Odmowa liscia w tym
  /// polozeniu czeka wiec tutaj, a exitSetpart zglasza ja albo porzuca.
  bool deferSetValueErrors_{false};
  std::string deferredSetValueError_;

  /// Ustawia odkladanie odmow na czas jednego liscia wyrazenia - patrz deferSetValueErrors_.
  /// @requirements-exempt SetValueCandidate: Zakres flagi deferSetValueErrors_; logike ma exitSetpart.
  struct SetValueCandidate {
    ParserListener &listener;
    SetValueCandidate(ParserListener &owner, const antlr4::ParserRuleContext *leaf) : listener(owner) {
      const auto *whole = dynamic_cast<const RQLParser::ExpTermContext *>(leaf->parent);
      listener.deferSetValueErrors_ =
          whole != nullptr && dynamic_cast<const RQLParser::SetpartContext *>(whole->parent) != nullptr;
    }
    ~SetValueCandidate() { listener.deferSetValueErrors_ = false; }
    SetValueCandidate(const SetValueCandidate &)            = delete;
    SetValueCandidate &operator=(const SetValueCandidate &) = delete;
  };

  void reportSemanticError(const std::string &message) {
    if (deferSetValueErrors_) {
      if (deferredSetValueError_.empty()) deferredSetValueError_ = message;
      return;
    }
    std::cerr << "Error: " << message << '\n';
    SPDLOG_ERROR("Parser: {}", message);
    if (semanticError_.empty()) semanticError_ = message;
  }

  void reportOutOfRange(const std::string &text) { reportSemanticError("numeric literal " + text + " is out of range"); }

  /// Jedyne wejscie do rationalResult z trzech postaci `rational_se`. Wszyscy czterej odbiorcy
  /// - interwal DECLARE, argument `&` i `%`, cel `-` - wymagaja liczby dodatniej, a gramatyka
  /// dopuszcza zero (`0`, `0.0`, `0/5`). Do 2026-09-26 zero przechodzilo parser: DECLARE padal
  /// na "Circular dependency" albo FatalError w qTree::getAvailableTimeIntervals, `&`/`%`/`-`
  /// na FatalError w kompilatorze - w kanale ad-hoc smierc dzialajacego serwera (#308).
  /// Przy odmowie rationalResult zostaje bez zmian, jak po bledzie z #306.
  void acceptInterval(const boost::rational<int> &value, const std::string &text) {
    if (value == 0) {
      reportSemanticError("interval " + text + " must be greater than zero");
      return;
    }
    rationalResult = value;
  }

  /// Czy ten rational_se jest wartoscia klauzuli TIMEOUT deklaracji, a nie interwalem (#347).
  ///
  /// Listener jest podpiety przez addParseListener, wiec biegnie W TRAKCIE parsowania: przy wyjsciu
  /// z rational_se pole etykiety timeout_value rodzica nie jest jeszcze przypisane. Token TIMEOUT jest
  /// juz natomiast dzieckiem deklaracji, bo gramatyka dopasowuje go przed liczba - a przy rational_se
  /// interwalu, ktory stoi wczesniej, jeszcze go nie ma.
  static bool isTimeoutValue(antlr4::tree::ParseTree *rational) {
    auto *declare = dynamic_cast<RQLParser::DeclareContext *>(rational->parent);
    return declare != nullptr && declare->TIMEOUT() != nullptr;
  }

  /// Rozdzial wartosci rational_se: TIMEOUT dopuszcza zero i idzie do timeoutResult, kazdy inny
  /// odbiorca przez acceptInterval() do rationalResult.
  void acceptRational(antlr4::tree::ParseTree *rational, const boost::rational<int> &value, const std::string &text) {
    if (isTimeoutValue(rational))
      timeoutResult = value;
    else
      acceptInterval(value, text);
  }

  /// Literal liczbowy; spoza zakresu - blad planu i wartosc zastepcza 0.
  ///
  /// Zero jest wypelnieniem, nie wynikiem: plan z bledem semantycznym jest odrzucany w calosci,
  /// ale listener idzie dalej przez kolejne reguly, wiec `program` i reszta stanu musza
  /// zachowac taki ksztalt, jaki mialyby przy poprawnej liczbie.
  template <typename T>
  T literal(const std::string &text) {
    if (const auto value = parseLiteral<T>(text)) return *value;
    reportOutOfRange(text);
    return T{};
  }

  /// Pozycja tokenu w pliku planu, w postaci komunikatow skladni: `line L:C`.
  [[nodiscard]] std::string position(const antlr4::Token *token) const {
    return "line " + std::to_string(firstLine_ + token->getLine() - 1) + ":" + std::to_string(token->getCharPositionInLine());
  }

  /// Wartosc odwolania `?NAZWA` w kontekscie calkowitym (#440) albo nullopt po zgloszonej odmowie.
  ///
  /// Uzycie przed deklaracja i nazwa nieznana to ten sam przypadek: tablica rosnie w kolejnosci
  /// planu, wiec pozniejszego LET jeszcze w niej nie ma. Stala dziesietna albo ulamek w kontekscie
  /// calkowitym jest odmowa, bo literal tej postaci bylby tu bledem skladni.
  ///
  /// Stala z adnotacja (#547, L5) jest tu dopuszczalna tylko jako INTEGER, z wartoscia po konwersji
  /// L3 - `LET N : INTEGER = 4/2` to 2.
  std::optional<int> constantValue(const antlr4::Token *ref, const std::string &what) {
    const RqlConstant *constant = findConstant(ref, what);
    if (constant == nullptr) return std::nullopt;
    if (constant->type) {
      if (*constant->type == rdb::INTEGER) return constant->integer;
      reportAnnotationMisuse(ref, *constant->type, what, "INTEGER");
      return std::nullopt;
    }
    if (constant->kind != RqlConstant::Kind::integer) {
      reportSemanticError(position(ref) + ": constant " + ref->getText() + " = " + constant->text + " in " + what +
                          " is not an integer");
      return std::nullopt;
    }
    return constant->integer;
  }

  /// Stala z tablicy, oznaczona jako uzyta, albo nullptr po zgloszonej odmowie.
  ///
  /// Tedy przechodzi KAZDY kontekst strukturalny (int_const, rational_se, indeks z `$`), wiec tu
  /// stoi odmowa D2 dla zmiennej VAR (#531): jej wartosc zmienia sie w wykonaniu, a te miejsca
  /// wyznaczaja ksztalt planu. Wyrazenie skalarne rozpoznaje zmienna wczesniej (exitExpConst).
  const RqlConstant *findConstant(const antlr4::Token *ref, const std::string &what) {
    const auto found = constants_.find(ref->getText().substr(1));
    if (found == constants_.end()) {
      reportSemanticError(position(ref) + ": constant " + ref->getText() + " in " + what +
                          " is not declared; LET must precede its first use");
      return nullptr;
    }
    found->second.used = true;
    if (found->second.variable) {
      reportVariableMisuse(ref, what);
      return nullptr;
    }
    return &found->second;
  }

  /// Odmowa D2 (#531): zmienna VAR poza wyrazeniem skalarnym SELECT i RULE WHEN.
  void reportVariableMisuse(const antlr4::Token *ref, const std::string &what) {
    reportSemanticError(position(ref) + ": variable " + ref->getText() + " cannot be used in " + what +
                        "; VAR is allowed only in scalar expressions of SELECT and RULE WHEN");
  }

  /// Odmowa L5 (#547), wzorem D2: adnotacja deklaruje typ wartosci w wyrazeniu, a kontekst strukturalny
  /// przyjmuje tylko adnotacje naturalna dla siebie (`accepted`) - bez cichej konwersji.
  void reportAnnotationMisuse(const antlr4::Token *ref, const rdb::descFld type, const std::string &what,
                              const std::string &accepted) {
    reportSemanticError(position(ref) + ": constant " + ref->getText() + " : " + std::string(rdb::GetStringdescFld(type)) +
                        " cannot be used in " + what + "; it takes a constant without annotation or annotated " + accepted);
  }

  /// Odwolanie do stalej w komunikacie: `?NAZWA = wartosc (line L:C)`.
  [[nodiscard]] std::string constantText(const antlr4::Token *ref, const RqlConstant &constant) const {
    return ref->getText() + " = " + constant.text + " (" + position(ref) + ")";
  }

  /// Literal dziesietny bez znaku jako liczba wymierna - jedyna konwersja `x.y` w rational_se,
  /// wspolna dla literalu i stalej. nullopt znaczy wartosc spoza zakresu.
  ///
  /// Zakres liczy sie tu wzgledem `rational<int>`, nie `double`. Rationalize() nie odmawia:
  /// wartosc od 2^31 w gore i niezerowa ponizej jej rozdzielczosci (1e-6) oddaje jako 0/1,
  /// wiec `3000000000.0` i `0.00000001` dawaly interwal zerowy, a plan padal dopiero
  /// w kompilatorze na mylacym "Circular dependency in stream definitions". Jawne `0.0` zostaje
  /// poza ta kontrola - to zerowy interwal, a nie literal spoza zakresu; odrzuca je acceptInterval().
  static std::optional<boost::rational<int>> rationalFromFloat(const std::string &text) {
    const auto value = parseLiteral<double>(text);
    if (!value) return std::nullopt;
    const auto rational = Rationalize(*value);
    if (rational == 0 && *value != 0) return std::nullopt;
    return rational;
  }

  /// Liczba `int_const` - literal albo stala - z tekstem do komunikatow. Brak wartosci znaczy, ze
  /// odmowa jest juz zgloszona.
  /// @requirements-exempt IntArg: Para tekst-wartosc do komunikatow; logike maja intArg i bounded.
  struct IntArg {
    std::string text;
    std::optional<int> value;
  };

  /// Tekst literalu zostaje doslowny, wiec komunikaty planow bez LET sie nie zmieniaja. Stala
  /// pokazuje nazwe, wartosc i pozycje: `?WINDOW = 0 (line 3:28)`.
  IntArg intArg(RQLParser::Int_constContext *ctx, const std::string &what) {
    if (ctx->CONST_REF() == nullptr) {
      const std::string text = ctx->getText();
      const auto value       = parseLiteral<int>(text);
      if (!value) reportOutOfRange(text);
      return {.text = text, .value = value};
    }
    const antlr4::Token *ref = ctx->CONST_REF()->getSymbol();
    const auto value         = constantValue(ref, what);
    return {.text  = ref->getText() + " = " + (value ? std::to_string(*value) : "?") + " (" + position(ref) + ")",
            .value = value};
  }

  /// Wymiar z przedzialu [min, max]; min to 0 albo 1.
  ///
  /// Literal jest tu DECIMAL, wiec wartosc ujemna moze przyjsc wylacznie ze stalej (#440). Zero
  /// przechodzilo parser tam, gdzie nic nie znaczy: krok 0 konczyl proces FatalError-em w kompilatorze,
  /// okno 0 przy tworzeniu magazynu, pojemnosc 0 przy pierwszym zapisie - w kanale ad-hoc i `--reset`
  /// smierc serwera (#308). Gorna granica (rdb/sizeLimits.hpp) zamyka te sama droge od drugiej strony:
  /// wartosc, ktora miesci sie w int, a jest absurdalna jako rozmiar, konczyla sie std::bad_alloc, OOM
  /// killerem albo przepelnieniem int dalej w silniku (A2 M11).
  /// Wartosc odrzucona wczesniej ma juz swoj komunikat; zastepcze 0 nie dostaje drugiego.
  int bounded(const std::string &what, RQLParser::Int_constContext *ctx, int min, int max = std::numeric_limits<int>::max()) {
    const IntArg arg = intArg(ctx, what);
    if (!arg.value) return 0;
    if (*arg.value < min)
      reportSemanticError(what + " " + arg.text + (min > 0 ? " must be greater than zero" : " must not be negative"));
    else if (*arg.value > max)
      reportSemanticError(what + " " + arg.text + " exceeds the limit " + std::to_string(max));
    return *arg.value;
  }

  /// Wartosc w miejscu `'-'? int_const`: minus neguje literal albo wartosc stalej (#440, O5), a granice
  /// [min, max] obowiazuja wartosc bezwzgledna - jak dla literalu z minusem. Stala ujemna bez minusa
  /// znaczy to samo, co literal ujemny w tym miejscu.
  int boundedSigned(const std::string &what, RQLParser::Int_constContext *ctx, bool negated, int min, int max) {
    const IntArg arg = intArg(ctx, what);
    if (!arg.value) return 0;
    const long long value     = negated ? -static_cast<long long>(*arg.value) : *arg.value;
    const long long magnitude = value < 0 ? -value : value;
    if (magnitude < min) {
      reportSemanticError(what + " " + arg.text + " must be greater than zero");
      return 0;
    }
    if (magnitude > max) {
      reportSemanticError(what + " " + arg.text + " exceeds the limit " + std::to_string(max));
      return 0;
    }
    return static_cast<int>(value);
  }

  /// Tekst odwolania z liczbami w miejscu stalych: `src[?I]` -> `src[3]`, `cells[?LAST-$]` ->
  /// `cells[23-$]` (#440). Kompilator czyta indeks z tekstu tokenu (expandStreamGenerators,
  /// rozwiazywanie pol), wiec stala musi zniknac juz tutaj; literal zostaje doslowny. Wartosc ujemna
  /// jest odmowa: literal w nawiasie jest zawsze nieujemny, a genIndexFolder nie zna minusa unarnego.
  std::string resolvedText(antlr4::tree::ParseTree &tree, const std::string &what) {
    if (auto *terminal = dynamic_cast<antlr4::tree::TerminalNode *>(&tree)) {
      const antlr4::Token *symbol = terminal->getSymbol();
      if (symbol->getType() != RQLParser::CONST_REF) return terminal->getText();
      const auto value = constantValue(symbol, what);
      if (value && *value < 0)
        reportSemanticError(position(symbol) + ": constant " + symbol->getText() + " = " + std::to_string(*value) + " in " +
                            what + " must not be negative");
      return std::to_string(value.value_or(0));
    }
    std::string text;
    for (auto *child : tree.children)
      text += resolvedText(*child, what);
    return text;
  }

  /// Strumien wskazany przez ON: wezel planu i numer instancji, gdy nazwa oznacza instancje rodziny (`ch$1`, #760).
  ///
  /// Nazwa strumienia, takze instancji, wygrywa z nazwa rodziny - jak w FROM i na liscie pol. Do 0.1.18 przy strumieniu
  /// i rodzinie o jednej nazwie regula trafiala do tego z nich, ktory stal wczesniej w tekscie.
  std::pair<query *, std::optional<int>> ruleTarget(const std::string &stream_name) {
    query *family = nullptr;
    std::pair<query *, std::optional<int>> found{nullptr, std::nullopt};
    for (auto &q : coreInstance) {
      if (q.generatorSize == query::notAGenerator) {
        if (q.id == stream_name) return {&q, std::nullopt};
        continue;
      }
      if (q.id == stream_name && family == nullptr) family = &q;
      for (int k = 0; k < q.generatorSize && found.first == nullptr; ++k)
        if (query::instanceName(q.id, k) == stream_name) found = {&q, k};
    }
    if (found.first == nullptr) found.first = family;
    return found;
  }

  /// Nazwy strumieni, na ktorych stanie regula: jeden strumien, jedna instancja albo cala rodzina.
  static std::vector<std::string> ruleStreams(const query &target, std::optional<int> instance) {
    if (target.generatorSize == query::notAGenerator) return {target.id};
    if (instance) return {query::instanceName(target.id, *instance)};
    if (target.generatorSize <= 0) return {};
    std::vector<std::string> streams;
    streams.reserve(static_cast<std::size_t>(target.generatorSize));
    for (int k = 0; k < target.generatorSize; ++k)
      streams.push_back(query::instanceName(target.id, k));
    return streams;
  }

  /// Plik zrzutu to <strumien>_<regula> z przyrostkiem _dump.tmp albo _dump_K.tmp
  /// (dumpManager::createDumpFile), a przyrostki nie daja tej samej nazwy. Dwie rozne pary o rownym
  /// rdzeniu (regula b_c na a i regula c na a_b) kasowalyby sobie nawzajem pliki zrzutu. Rdzen
  /// porownujemy bez wielkosci liter: na systemie plikow nieczulym na nia (domyslnie macOS) Ab_r
  /// i ab_R to ten sam plik, a poprawnosc planu nie moze zalezec od hosta. Rodzina generatora pisze
  /// pliki swoich instancji (rodzina$k), a taka nazwe moze nosic takze zwykly strumien (#760).
  std::string dumpFileCollision(const query &target, std::optional<int> instance, const std::string &rule_name) {
    const auto stem = [](const std::string &stream, const std::string &name) {
      std::string text = stream + "_" + name;
      std::ranges::transform(text, text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      return text;
    };
    std::map<std::string, std::string> wanted;  // rdzen pliku -> strumien nowej reguly
    for (const auto &stream : ruleStreams(target, instance))
      wanted.emplace(stem(stream, rule_name), stream);
    for (const auto &q : coreInstance)
      for (const auto &existing : q.lRules) {
        if (existing.action != rule::DUMP) continue;
        for (const auto &stream : ruleStreams(q, existing.generatorInstance)) {
          const auto same = wanted.find(stem(stream, existing.name));
          if (same == wanted.end()) continue;
          return fmt::format(
              "Rule '{0}' on stream '{1}' would write the same dump file as rule '{2}' on stream '{3}' ({1}_{0}_dump*.tmp); "
              "rename the rule or the stream",
              rule_name, same->second, existing.name, stream);
        }
      }
    return {};
  }

  /// Dopina regule do strumienia wskazanego przez ON. Zwraca pusty napis albo powod odmowy;
  /// przy odmowie plan pozostaje nietkniety, wiec wolajacy odrzuca calosc bez sladu po regule.
  std::string buildRule(const std::string &stream_name, const std::string &rule_name) {
    const auto [target, instance] = ruleTarget(stream_name);
    if (target == nullptr)
      return "Rule '" + rule_name + "' refers to stream '" + stream_name + "', but no such stream is defined";
    if (target->isDeclaration())
      return "Rule '" + rule_name + "' cannot be attached to declaration stream '" + stream_name + "'";
    for (const auto &existing : target->lRules)
      // Regula calej rodziny stoi na kazdej instancji, a reguly dwoch roznych instancji moga miec jedna nazwe.
      if (existing.name == rule_name && (!existing.generatorInstance || !instance || *existing.generatorInstance == *instance)) {
        std::string message = "Rule '";
        message += rule_name;
        message += "' is already defined on stream '";
        message += existing.generatorInstance ? query::instanceName(target->id, *existing.generatorInstance) : stream_name;
        message += '\'';
        return message;
      }

    rule ruleConstruct(rule_name, ruleCondition);
    ruleConstruct.generatorInstance = instance;
    switch (actionType) {
      case rule::DUMP:
        // Zakres pusty odrzucamy juz tutaj, bo dalej czeka na niego FatalError w
        // compiler::computeRequiredCapacities() - a w sciezce ad-hoc FatalError to smierc
        // serwera. Rownosc granic nie opisuje zadnego zrzutu, wiec nic sie nie traci.
        if (dump_left >= dump_right)
          return "Rule '" + rule_name + "': dump range [" + std::to_string(dump_left) + ".." + std::to_string(dump_right) +
                 "] is empty, left bound must be less than right bound";
        if (std::string collision = dumpFileCollision(*target, instance, rule_name); !collision.empty()) return collision;
        ruleConstruct.action         = rule::DUMP;
        ruleConstruct.dumpRange      = std::make_pair(dump_left, dump_right);
        ruleConstruct.dump_retention = dump_retention;
        break;
      case rule::SYSTEM:
        ruleConstruct.action        = rule::SYSTEM;
        ruleConstruct.systemCommand = systemCommand;
        break;
      case rule::SET:
        ruleConstruct.action      = rule::SET;
        ruleConstruct.setTarget   = setTarget;
        ruleConstruct.setValue    = setValue;
        ruleConstruct.setPosition = setPosition;
        break;
      default:
        return "Rule '" + rule_name + "' on stream '" + stream_name + "' has an unknown action";
    }

    // Plan jest parsowany po jednej instrukcji, w kolejnosci tekstu, a reguly nie znikaja z planu
    // w trakcie parsowania - liczba regul juz dopietych jest wiec numerem tej reguly w tekscie (D3).
    for (const auto &q : coreInstance)
      ruleConstruct.textOrder += q.lRules.size();
    target->lRules.push_back(std::move(ruleConstruct));
    return {};
  }

 public:
  ParserListener(qTree &coreInstance, antlr4::Parser &parser, size_t firstLine, RqlConstants &constants)
      : coreInstance(coreInstance),
        firstLine_(firstLine),
        parser_(parser),
        constants_(constants) {};

  [[nodiscard]] const std::string &semanticError() const { return semanticError_; }

 private:
  /// Zlamany niezmiennik listenera: rzuca, zamiast konczyc proces.
  ///
  /// Odpowiednik abortParse() dla drogi NIE-skladniowej. Zdjecie listenerow jest tak samo
  /// konieczne: rozwijanie stosu przechodzi przez `finally` generowanego kodu
  /// (antlrcpp::FinalAction), ktore wola exitRule(), a to wola kolejne exitXxx() na
  /// kontekscie zatrzymanym w polowie budowy. Pierwsza wersja tej naprawy po stronie RQL
  /// rzucala bez zdjecia listenerow i padala tam segfaultem.
  ///
  /// NIE jest to kanal dla bledow uzytkownika; te ida przez reportSemanticError(), ktore
  /// wraca statusem i nie wymaga zadnego z tych zabiegow.
  [[noreturn]] void abortInternal(const std::string &message) {
    SPDLOG_CRITICAL("Parser: {}", message);
    parser_.removeParseListeners();
    throw RQLInternalError{message};
  }

 public:
  void enterProg(RQLParser::ProgContext *ctx) override {}

  void exitFieldID(RQLParser::FieldIDContext *ctx) override { recpToken(PUSH_ID3, ctx->getText()); }
  void exitFieldIDUnderline(RQLParser::FieldIDUnderlineContext *ctx) override { recpToken(PUSH_IDX, ctx->getText()); }
  void exitFieldIDColumnName(RQLParser::FieldIDColumnNameContext *ctx) override { recpToken(PUSH_ID1, ctx->getText()); }

  /// `strumien[k]` - indeks jest literalem DECIMAL, rownie nieograniczonym jak kazdy inny.
  /// Do 2026-09-27 kompilator czytal go przez atoi: `core0[4294967296]` liczylo sie po cichu
  /// jako `core0[0]`, a `core0[4294967295]` dawalo PUSH_ID z indeksem -1, ktory ad-hoc
  /// przechodzil z "OK" i konczyl serwer przy pierwszym rekordzie (#306, A2 M10).
  void exitFieldIDTable(RQLParser::FieldIDTableContext *ctx) override {
    if (ctx->column_index->CONST_REF() == nullptr && !parseLiteral<int>(ctx->column_index->getText()))
      reportOutOfRange(ctx->column_index->getText());
    recpToken(PUSH_ID2, resolvedText(*ctx, "field index"));
  }

  /// `cells[$]`, `cells[23-$]` - indeks z numerem instancji generatora.
  ///
  /// Wystawia DOKLADNIE ten sam token co `cells[3]`: rozny jest wylacznie tekst, ktory
  /// compiler::expandStreamGenerators() zwija do postaci literalowej zanim zobaczy go
  /// ktorykolwiek dalszy przebieg. Osobny opcode byl tu zbedny.
  void exitFieldIDGenerated(RQLParser::FieldIDGeneratedContext *ctx) override {
    recpToken(PUSH_ID2, resolvedText(*ctx, "generator index"));
  }

  void exitExpAddSub(RQLParser::ExpAddSubContext *ctx) override {
    recpToken(ctx->op->getType() == RQLParser::PLUS ? ADD : SUBTRACT);
  }
  void exitExpPow(RQLParser::ExpPowContext *ctx) override { recpToken(POWER); }
  void exitExpMulDiv(RQLParser::ExpMulDivContext *ctx) override {
    recpToken(ctx->op->getType() == RQLParser::STAR ? MULTIPLY : DIVIDE);
  }
  void exitExpAnd(RQLParser::ExpAndContext *ctx) override { recpToken(AND); }
  void exitExpOr(RQLParser::ExpOrContext *ctx) override { recpToken(OR); }
  void exitTerm_logic(RQLParser::Term_logicContext *ctx) override {
    if (ctx->op == nullptr) return;
    switch (ctx->op->getType()) {
      case RQLParser::IS_EQ:
        recpToken(CMP_EQUAL);
        break;
      case RQLParser::IS_NQ:
        recpToken(CMP_NOT_EQUAL);
        break;
      case RQLParser::IS_GR:
        recpToken(CMP_GT);
        break;
      case RQLParser::IS_LS:
        recpToken(CMP_LT);
        break;
      case RQLParser::IS_GE:
        recpToken(CMP_GE);
        break;
      case RQLParser::IS_LE:
        recpToken(CMP_LE);
        break;
      default:
        break;
    }
  }
  void exitExpNot(RQLParser::ExpNotContext *ctx) override { recpToken(NOT); }

  /// `-a`, `+a`, `~a` nad dowolnym `term` - operand dolozyl juz swoje tokeny, tu dochodzi operator.
  /// `+` jest tozsamoscia i tokenu nie ma. Literal ujemny (`-2`) tu nie trafia, bo jest
  /// prymitywem `ExpDec`/`ExpFloat`.
  void exitUnary_op_expression(RQLParser::Unary_op_expressionContext *ctx) override {
    if (ctx->BIT_NOT() != nullptr)
      recpToken(BIT_NOT);
    else if (ctx->MINUS() != nullptr)
      recpToken(NEGATE);
  }

  /// `$` poza nawiasami kwadratowymi - numer instancji jako wartosc.
  ///
  /// Wartosci jeszcze nie znamy (jest nia numer instancji, ktory powstanie dopiero przy
  /// ekspansji), wiec token jest tymczasowy: expandStreamGenerators() zamienia go na
  /// PUSH_VAL. PUSH_GENIDX, ktory przezyl ten przebieg, jest bledem kompilacji - znaczy
  /// `$` uzyte poza generatorem.
  void exitExpGenIndex(RQLParser::ExpGenIndexContext *ctx) override { recpToken(PUSH_GENIDX); }

 private:
  /// Poczatki podprogramow argumentow okna - pozycja w `program` w chwili wejscia w regule.
  ///
  /// Stos, a nie pojedyncza zmienna, bo gramatyka dopuszcza `MIN(MAX(a[0]:2):3)`: znacznik
  /// wewnetrznego okna musi zdjac sie przed zewnetrznym. Samo zagniezdzenie odrzuca dopiero
  /// kompilator, ktory jako jedyny widzi, ze historia zrodla nie zawiera wynikow okna.
  ///
  /// Znaczniki sa wazne w obrebie JEDNEGO wyrazenia - `program` czysci exitExpression().
  std::vector<size_t> windowArgMarks;

 public:
  void enterWindow_agg(RQLParser::Window_aggContext *ctx) override { windowArgMarks.push_back(program.size()); }

  /// `MIN(cells[0] : 10)` - agregat okna REKORDOWEGO w liscie SELECT.
  ///
  /// Argument jest WYRAZENIEM, wiec jego tokeny doklada juz podregula `expression_factor`;
  /// ten listener dopisuje operator, ktory niesie DWIE liczby: szerokosc okna i pozycje
  /// pierwszego tokenu argumentu. Bez tej drugiej nie da sie odroznic argumentu od tego, co
  /// stalo w programie wczesniej - `x + MIN(y[0]:2)` i `MIN(x+y[0]:2)` roznia sie wylacznie
  /// nia. compiler::resolveWindowAggregates() zabiera oba i zostawia jeden bezargumentowy
  /// token z indeksem grupy okna.
  ///
  /// Okno jest zawsze PRZESUWNE co rekord - powod przy regule `window_agg` w RQL.g4.
  /// Szerokosc spoza 1..kMaxHistoryReach odrzucamy tutaj (A2 M11): kazdy rekord okna to rekord
  /// historii zrodla, wiec literal w zakresie int, ale absurdalny, stawal sie pojemnoscia bufora.
  void exitWindow_agg(RQLParser::Window_aggContext *ctx) override {
    const int width = bounded("record window width", ctx->width, 1, rdb::limits::kMaxHistoryReach);
    if (windowArgMarks.empty())
      abortInternal(fmt::format("RQLParser::exitWindow_agg: no argument mark for '{}'", ctx->getText()));
    const auto argStart = static_cast<int>(windowArgMarks.back());
    windowArgMarks.pop_back();
    const auto shape = std::make_pair(width, argStart);

    const auto name = lowercased(ctx->children[0]->getText());
    if (name == "min")
      recpToken(WINDOW_MIN, shape);
    else if (name == "max")
      recpToken(WINDOW_MAX, shape);
    else if (name == "avg")
      recpToken(WINDOW_AVG, shape);
    else if (name == "sumc")
      recpToken(WINDOW_SUM, shape);
    else
      // Gramatyka ogranicza nazwe do MIN|MAX|AVG|SUMC (RQL.g4 window_agg), wiec inna nazwa
      // znaczy rozjazd listenera z gramatyka - blad w tym kodzie, nie w zapytaniu.
      abortInternal(fmt::format("RQLParser::exitWindow_agg: unknown aggregate '{}'", ctx->children[0]->getText()));
  }

  void exitExpFloat(RQLParser::ExpFloatContext *ctx) override {
    const SetValueCandidate candidate(*this, ctx);
    recpToken(PUSH_VAL, literal<float>(ctx->getText()));
  }
  void exitExpDec(RQLParser::ExpDecContext *ctx) override {
    const SetValueCandidate candidate(*this, ctx);
    recpToken(PUSH_VAL, literal<int>(ctx->getText()));
  }

  /// `?NAZWA` i `-?NAZWA` w wyrazeniu (#440, etap B) - ten sam token co literal `'-'? DECIMAL` albo
  /// `'-'? FLOAT`. Dziesietna parsuje sie z tekstu stalej ta sama funkcja co literal (FLOAT, nie double
  /// rzutowany na float), a minus neguje wartosc (O5); oba zabiegi sa dokladne. Ulamka literalem tu
  /// zapisac sie nie da - `1/40` w wyrazeniu to dzielenie calkowite, czyli 0 - wiec jest odmowa.
  /// Wartosc zastepcza 0 trzyma ksztalt programu po odmowie, jak w literal().
  void exitExpConst(RQLParser::ExpConstContext *ctx) override {
    const SetValueCandidate candidate(*this, ctx);
    const antlr4::Token *ref = ctx->CONST_REF()->getSymbol();
    const bool negated       = ctx->MINUS() != nullptr;
    // Zmienna VAR (#531) nie znika jak stala: czyta ja ewaluator w kazdym takcie. Argument okna
    // rekordowego liczy sie na rekordach historii, wiec biezaca wartosc zmiennej dzialalaby wstecz
    // na rekordy sprzed jej zmiany - etap A tego miejsca nie otwiera (decyzja 2026-10-19).
    if (const auto found = constants_.find(ref->getText().substr(1)); found != constants_.end() && found->second.variable) {
      found->second.used = true;
      if (!windowArgMarks.empty()) reportVariableMisuse(ref, "record window argument");
      // NOLINTNEXTLINE(bugprone-unchecked-optional-access): sprawdzone w warunku; checker gubi to przez dwa `found->`
      recpToken(PUSH_VAR, std::make_pair(found->first, static_cast<int>(*found->second.variable)));
      if (negated) recpToken(NEGATE);
      return;
    }
    const RqlConstant *constant = findConstant(ref, "expression");
    if (constant == nullptr) {
      recpToken(PUSH_VAL, 0);
      return;
    }
    // Stala z adnotacja (#547, L4) to PUSH_VAL w typie z adnotacji - takze RATIONAL, ktorego literal
    // w wyrazeniu nie istnieje. Minus neguje wartosc w tym typie: konwersja idzie z zanegowanego
    // tekstu, wiec `-?N` dla UINT jest odmowa, a nie zawinieciem.
    if (constant->type) {
      const auto value = convertLiteral(negated ? negatedLiteral(*constant) : *constant, *constant->type);
      if (!value)
        reportSemanticError("expression " + std::string(negated ? "-" : "") + constantText(ref, *constant) +
                            " is out of range for " + std::string(rdb::GetStringdescFld(*constant->type)));
      recpToken(PUSH_VAL, value.value_or(0));
      return;
    }
    switch (constant->kind) {
      case RqlConstant::Kind::integer: {
        const long long value = negated ? -static_cast<long long>(constant->integer) : constant->integer;
        if (!std::in_range<int>(value)) reportSemanticError("expression -" + constantText(ref, *constant) + " is out of range");
        recpToken(PUSH_VAL, std::in_range<int>(value) ? static_cast<int>(value) : 0);
        break;
      }
      case RqlConstant::Kind::decimal: {
        // LET sprawdzil zakres double; FLOAT ma wezszy, jak dla literalu w tym miejscu.
        const auto value = parseLiteral<float>(constant->text);
        if (!value) reportSemanticError("expression " + constantText(ref, *constant) + " is out of range");
        recpToken(PUSH_VAL, negated ? -value.value_or(0) : value.value_or(0));
        break;
      }
      case RqlConstant::Kind::fraction:
        reportSemanticError("constant " + constantText(ref, *constant) +
                            " is a fraction, which an expression has no literal for; write it as a decimal");
        recpToken(PUSH_VAL, 0);
        break;
    }
  }
  void exitExpString(RQLParser::ExpStringContext *ctx) override {
    auto text = ctx->getText();
    // Strip surrounding single quotes
    if (text.size() >= 2) {
      text.erase(text.size() - 1);
      text.erase(0, 1);
    }
    program.emplace_back(PUSH_VAL, rdb::descFldVT(text));
  }
  //  void exitExpRational(RQLParser::ExpRationalContext *ctx) { program.push_back(token(PUSH_VAL, rationalResult)); }

  void exitSExpHash(RQLParser::SExpHashContext *ctx) override { recpToken(STREAM_HASH); }

  void exitSExpAnd(RQLParser::SExpAndContext *ctx) override {
    recpToken(PUSH_VAL, rationalResult);
    recpToken(STREAM_DEHASH_DIV);
  }

  void exitSExpMod(RQLParser::SExpModContext *ctx) override {
    recpToken(PUSH_VAL, rationalResult);
    recpToken(STREAM_DEHASH_MOD);
  }

  void exitStreamMin(RQLParser::StreamMinContext *ctx) override { recpToken(STREAM_MIN); }
  void exitStreamMax(RQLParser::StreamMaxContext *ctx) override { recpToken(STREAM_MAX); }
  void exitStreamAvg(RQLParser::StreamAvgContext *ctx) override { recpToken(STREAM_AVG); }
  void exitStreamSum(RQLParser::StreamSumContext *ctx) override { recpToken(STREAM_SUM); }

  // Notacja przyrostkowa `strumien.avg` jest wygaszana na rzecz AVG(strumien) - patrz
  // exitStream_fn_call(). Ostrzezenie stoi TUTAJ, a nie w exitStreamMin/Max/Avg/Sum,
  // bo reguly `agregator` uzywa takze `term : agregator # ExpAgg`, gdzie `avg` jest
  // odwolaniem do POLA wyniku reduktora, a nie operatorem strumieniowym. Ostrzezenie
  // w tamtym miejscu krzyczaloby na poprawny zapis SELECT-a.
  void exitSExpAgregate_proforma(RQLParser::SExpAgregate_proformaContext *ctx) override {
    auto functionName = ctx->agregator()->getText();
    std::ranges::transform(functionName, functionName.begin(), ::toupper);
    SPDLOG_WARN("RQL: notation '{}' is deprecated; use the functional form {}({})", ctx->getText(), functionName,
                ctx->stream_expression()->getText());
    // Ten sam komunikat w zapytaniu: log wyzej Release wycina, a fasada osadzona oddaje go hostowi (#476).
    qry.deprecatedNotations.push_back(std::format("line {}: notation '{}' is deprecated; use the functional form {}({})",
                                                  firstLine_ + ctx->getStart()->getLine() - 1, ctx->getText(), functionName,
                                                  ctx->stream_expression()->getText()));
  }

  /// AVG/MIN/MAX/SUMC w postaci funkcyjnej nad WYRAZENIEM strumieniowym.
  ///
  /// Nie wnosi nic do wykonania: dokleja ten sam token reduktora, ktory dokladalaby notacja
  /// przyrostkowa. Roznica jest w zasiegu - postac funkcyjna domyka argument wlasnymi
  /// nawiasami, wiec bierze cale wyrazenie niezaleznie od drabiny priorytetow, podczas gdy
  /// `.agg` siega tylko po operand poziomu postfiksowego. Do 2026-08-29 `.agg` przyjmowalo
  /// wylacznie stream_factor i okno trzeba bylo materializowac osobnym zapytaniem:
  ///
  ///     SELECT * STREAM w FROM sq@(125,1000)
  ///     SELECT * STREAM s FROM w.sumc
  ///
  /// Postac funkcyjna bierze cale stream_expression, wiec ta sama para to jedno zapytanie
  /// `FROM SUMC(sq@(125,1000))`. Program klauzuli FROM wychodzi identyczny po sklejeniu
  /// - [PUSH_STREAM sq, STREAM_AGSE(125,1000), STREAM_SUM] - a rozbija go z powrotem na dwa
  /// wezly compiler::extractIntermediateStreams(). DAG jest ten sam; znika tylko koniecznosc
  /// nazwania okna w RQL.
  void exitStream_fn_call(RQLParser::Stream_fn_callContext *ctx) override {
    if (ctx->MIN() != nullptr)
      recpToken(STREAM_MIN);
    else if (ctx->MAX() != nullptr)
      recpToken(STREAM_MAX);
    else if (ctx->AVG() != nullptr)
      recpToken(STREAM_AVG);
    else if (ctx->SUMC() != nullptr)
      recpToken(STREAM_SUM);
    else
      // Jak wyzej: RQL.g4 stream_fn_call wylicza dokladnie te cztery nazwy.
      abortInternal(fmt::format("RQLParser::exitStream_fn_call: unknown stream function '{}'", ctx->getText()));
  }
  void exitSExpPlus(RQLParser::SExpPlusContext *ctx) override { recpToken(STREAM_ADD); }
  void exitSExpMinus(RQLParser::SExpMinusContext *ctx) override { recpToken(STREAM_SUBTRACT, rationalResult); }

  void exitSExpAgse(RQLParser::SExpAgseContext *ctx) override {
    // Minus przed szerokoscia jest legalny (kompilator bierze abs), wiec zerem jest tez `-0`.
    const bool negated = ctx->children[kAgseWindowSignChildIndex]->getText() == "-";
    const int window   = boundedSigned("AGSE window", ctx->window, negated, 1, rdb::limits::kMaxHistoryReach);
    const int step     = bounded("AGSE step", ctx->step, 1, rdb::limits::kMaxHistoryReach);

    program.emplace_back(STREAM_AGSE, std::make_pair(step, window));
  }

  /// Nazwa funkcji jest w gramatyce zwyklym ID, wiec autor moze ja napisac dowolna
  /// wielkoscia liter. Do tokena idzie postac KANONICZNA z rqlFunctions.hpp, a nie ta
  /// napisana w zapytaniu - uzasadnienie przy definicji tabeli.
  ///
  /// Nazwy NIEZNANEJ nie odrzucamy tutaj: `compiler::checkFunctionCalls()` raportuje ja przez
  /// `Check result:` razem z pozostalymi kontrolami planu. Nieznana nazwa jedzie wiec dalej
  /// w postaci doslownej, zeby komunikat pokazal to, co napisal autor.
  void exitFunction_call(RQLParser::Function_callContext *ctx) override {
    const std::string written = ctx->fn->getText();
    const auto known          = rdb::findRqlFunction(written);
    const std::string name    = known ? std::string(known->canonical) : written;

    // Szerokosc `to_string(x : N)` to dlugosc pola STRING, wiec ma granice pola (A2 M11).
    if (ctx->width != nullptr)
      recpToken(CALL2, std::make_pair(name, bounded(name + " width", ctx->width, 1, rdb::limits::kMaxFieldLength)));
    else
      recpToken(CALL, name);
  }

  // page 119 - The Definitive ANTL4 Reference Guide
  void exitDeclare(RQLParser::DeclareContext *ctx) override {
    qry.filename = ctx->file_name->getText();
    // This removes ''
    qry.filename.erase(qry.filename.size() - 1);
    qry.filename.erase(0, 1);
    qry.isDeprecatedFile = (ctx->kind->getType() == RQLParser::FILE);
    switch (ctx->kind->getType()) {
      case RQLParser::BINFILE:
        qry.kind = sourceKind::binFile;
        break;
      case RQLParser::TEXTFILE:
        qry.kind = sourceKind::textFile;
        break;
      case RQLParser::DEVICE:
        qry.kind = sourceKind::device;
        break;
      default:
        qry.kind = resolveDeprecatedFile(qry.filename);
    }
    const std::string keyword(qry.isDeprecatedFile ? "FILE" : sourceKindKeyword(qry.kind));
    qry.declarationLine = firstLine_ + ctx->getStart()->getLine() - 1;
    // Blad planu juz tutaj. Bez tego pusta nazwa przechodzila parser i kompilacje, a zatrzymywal
    // ja dopiero FatalError w rdb::StoragePaths przy rejestracji w modelu - w sciezce ad-hoc juz
    // po imporcie do zywego planu, czyli smierc dzialajacego serwera.
    if (qry.filename.empty())
      reportSemanticError(keyword + " of stream " + ctx->ID()->getText() + " requires a non-empty file name");
    qry.id           = ctx->ID()->getText();
    qry.rInterval    = rationalResult;
    qry.isDisposable = (ctx->DISPOSABLE() != nullptr);
    qry.isOneShot    = (ctx->ONESHOT() != nullptr);
    qry.isLoop       = (ctx->LOOP() != nullptr);
    qry.isHold       = (ctx->HOLD() != nullptr);
    // LOOP (#659) to zawijanie wymuszone, ONESHOT - jego zakaz; razem nie maja znaczenia.
    if (qry.isLoop && qry.isOneShot) reportSemanticError("DECLARE " + qry.id + ": LOOP and ONESHOT exclude each other");
    // DEVICE to zrodlo zywe (#346): HOLD nie zatrzymuje producenta, tylko gromadzi zaleglosc,
    // a DISPOSABLE kasowalby sciezke urzadzenia albo FIFO. ONESHOT jest dozwolony od #347:
    // wyczerpaniem DEVICE jest pierwszy EOF po otrzymaniu danych (binaryDeviceRO::fill).
    if (qry.kind == sourceKind::device) {
      const std::string what =
          qry.isDeprecatedFile ? "FILE '" + qry.filename + "' resolves as DEVICE, which" : std::string("DEVICE");
      for (const auto &[present, option] : {std::pair{qry.isDisposable, "DISPOSABLE"}, std::pair{qry.isHold, "HOLD"}})
        if (present)
          reportSemanticError("DECLARE " + qry.id + ": " + what + " does not take " + option +
                              "; DISPOSABLE and HOLD apply to BINFILE and TEXTFILE");
      // DEVICE nigdy nie przewija (binaryDeviceRO), wiec LOOP nie mialby czego zawijac.
      if (qry.isLoop)
        reportSemanticError("DECLARE " + qry.id + ": " + what + " does not take LOOP; a live source never rewinds");
    }
    // TIMEOUT (#347) ma sens tylko przy zrodle zywym. Forma przestarzala nie przyjmuje klauzul
    // wcale - takze wtedy, gdy regula ze sciezki wybrala DEVICE - wiec komunikat podpowiada jawne
    // slowo. Wartosc ujemna nie ma znaczenia "czekaj bez konca": takiego terminu nie ma.
    if (ctx->TIMEOUT() != nullptr) {
      std::string text = ctx->timeout_value->getText();
      // Znak przy stalej rozliczyl juz exitRationalAsConst (O5), a jej tekst niesie wartosc i pozycje.
      auto *constRef = dynamic_cast<RQLParser::RationalAsConstContext *>(ctx->timeout_value);
      if (constRef != nullptr) {
        const antlr4::Token *ref = constRef->CONST_REF()->getSymbol();
        if (const auto found = constants_.find(ref->getText().substr(1)); found != constants_.end())
          text = constantText(ref, found->second);
      }
      // Brak wartosci znaczy, ze przebieg rational_se juz zglosil literal (zakres, zerowy mianownik).
      if (timeoutResult) {
        if (ctx->timeout_sign != nullptr && constRef == nullptr)
          reportSemanticError("DECLARE " + qry.id + ": TIMEOUT -" + text + " must not be negative");
        else if (boost::rational_cast<double>(*timeoutResult) > rdb::limits::kMaxDeviceTimeoutSeconds)
          reportSemanticError("DECLARE " + qry.id + ": TIMEOUT " + text + " exceeds the limit " +
                              std::to_string(static_cast<long long>(rdb::limits::kMaxDeviceTimeoutSeconds)) + " s");
        else
          qry.timeoutSeconds = *timeoutResult;
      }
      if (qry.isDeprecatedFile)
        reportSemanticError("DECLARE " + qry.id + ": deprecated FILE does not take TIMEOUT; declare the source with DEVICE '" +
                            qry.filename + "'");
      else if (qry.kind != sourceKind::device)
        reportSemanticError("DECLARE " + qry.id + ": " + keyword + " does not take TIMEOUT; TIMEOUT applies to DEVICE");
    }
    // Ta sama odmowa co w exitSelect: klient bral kazdy rekord deklaracji o tej nazwie
    // za sygnal zamkniecia serwera i konczyl sie "no data in stream".
    if (qry.id == constants::Reserved_id_oob)
      reportSemanticError(std::string(constants::Reserved_id_oob) + " is reserved stream name");
    coreInstance.push_back(qry);
    qry.reset();
    timeoutResult.reset();
    fieldCount = 0;
  }

  // https://www.programiz.com/cpp-programming/string-float-conversion
  // https://www.geeksforgeeks.org/converting-strings-numbers-cc/

  void exitRationalAsFloat(RQLParser::RationalAsFloatContext *ctx) override {
    const std::string text = ctx->FLOAT()->getText();
    const auto rational    = rationalFromFloat(text);
    if (!rational) {
      reportOutOfRange(text);
      return;
    }
    acceptRational(ctx, *rational, text);
  }

  /// `?NAZWA` w rational_se (#440, etap B): wartosc bezwzgledna stalej przechodzi te sama konwersje
  /// co literal jej postaci - `n`, `x.y`, `a/b` - wiec plan jest nie do odroznienia od literalowego.
  /// Literal stoi tu zawsze bez znaku, dlatego stala ujemna jest odmowa. Wyjatkiem jest TIMEOUT, gdzie
  /// gramatyka dopuszcza minus: `-?T` neguje wartosc stalej (O5), a odmowa dotyczy dopiero wyniku
  /// ujemnego. Zero przechodzi dalej - interwal odrzuca je acceptInterval(), TIMEOUT je przyjmuje.
  void exitRationalAsConst(RQLParser::RationalAsConstContext *ctx) override {
    const antlr4::Token *ref    = ctx->CONST_REF()->getSymbol();
    const bool timeout          = isTimeoutValue(ctx);
    const std::string what      = timeout ? "TIMEOUT" : "interval";
    const RqlConstant *constant = findConstant(ref, what);
    if (constant == nullptr) return;
    const std::string text = constantText(ref, *constant);

    bool negative = false;
    std::optional<boost::rational<int>> magnitude;
    if (constant->type) {
      // L5 (#547): tylko INTEGER albo RATIONAL, z wartoscia po konwersji L3 - dokladnie, z tekstu.
      // Modul liczy sie z tekstu bez znaku, bo `-2147483648` nie ma modulu w rational<int>.
      if (*constant->type != rdb::INTEGER && *constant->type != rdb::RATIONAL) {
        reportAnnotationMisuse(ref, *constant->type, what, "INTEGER or RATIONAL");
        return;
      }
      negative = constant->text.starts_with('-');
      if (const auto value = convertLiteral(negative ? negatedLiteral(*constant) : *constant, rdb::RATIONAL))
        magnitude = std::get<boost::rational<int>>(*value);
    } else
      switch (constant->kind) {
        case RqlConstant::Kind::integer:
          negative = constant->integer < 0;
          // Modul najmniejszej wartosci int sie w int nie miesci - jak literal 2147483648.
          if (const long long value = std::abs(static_cast<long long>(constant->integer)); std::in_range<int>(value))
            magnitude = boost::rational<int>(static_cast<int>(value));
          break;
        case RqlConstant::Kind::decimal:
          negative  = constant->text.starts_with('-');
          magnitude = rationalFromFloat(negative ? constant->text.substr(1) : constant->text);
          break;
        case RqlConstant::Kind::fraction:
          negative  = constant->nom < 0;
          magnitude = boost::rational<int>(std::abs(constant->nom), constant->den);
          break;
      }
    // Przy TIMEOUT nazwa strumienia jest juz znana, a komunikaty literalu ja podaja (exitDeclare).
    std::string owner;
    if (timeout) {
      const auto *declare = dynamic_cast<RQLParser::DeclareContext *>(ctx->parent);
      owner               = "DECLARE " + declare->stream_name->getText() + ": ";
      if (declare->timeout_sign != nullptr) negative = !negative;
    }
    if (negative && magnitude != boost::rational<int>(0)) {
      reportSemanticError(owner + what + " " + text + (timeout ? " must not be negative" : " must be greater than zero"));
      return;
    }
    if (!magnitude) {
      reportSemanticError(owner + what + " " + text + " is out of range");
      return;
    }
    acceptRational(ctx, *magnitude, text);
  }

  void exitRationalAsDecimal(RQLParser::RationalAsDecimalContext *ctx) override {
    const std::string text = ctx->DECIMAL()->getText();
    const auto value       = parseLiteral<int>(text);
    // Bez wartosci zastepczej z literal(): zastepcze 0 dolozyloby na stderr drugi, falszywy
    // komunikat o zerowym interwale.
    if (!value) {
      reportOutOfRange(text);
      return;
    }
    acceptRational(ctx, *value, text);
  }

  void exitFraction(RQLParser::FractionContext *ctx) override {
    const std::string nomText = ctx->children[0]->getText();
    const std::string denText = ctx->children[2]->getText();
    const auto nom            = parseLiteral<int>(nomText);
    const auto den            = parseLiteral<int>(denText);
    // Bez wartosci zastepczej z literal(): zastepcze 0 w mianowniku dolozyloby na stderr drugi,
    // falszywy komunikat o zerowym mianowniku.
    if (!nom || !den) {
      reportOutOfRange(nom ? denText : nomText);
      return;
    }
    // Blad planu, nie FatalError: `xqry -a` z `1/0` konczyl dzialajacy serwer. rationalResult
    // zostaje bez zmian - plan z bledem semantycznym jest odrzucany w calosci, a konstruktor
    // boost::rational z zerowym mianownikiem rzuca.
    if (*den == 0) {
      reportSemanticError("fraction " + ctx->getText() + " has a zero denominator");
      return;
    }
    // Ulamek stoi pod alternatywa RationalAsFraction_proforma - to ona jest dzieckiem deklaracji.
    acceptRational(ctx->parent, boost::rational<int>(*nom, *den), ctx->getText());
  }

  void exitSelect(RQLParser::SelectContext *ctx) override {
    // Kazda instancja generatora to kopia zapytania i wlasny strumien, wiec rozmiar ma granice planu (A2 M11).
    qry.generatorSize = (ctx->gen_size != nullptr)
                            ? bounded("stream generator size", ctx->gen_size, 1, static_cast<int>(rdb::limits::kMaxPlanStreams))
                            : query::notAGenerator;

    // this loop creates field names in streamName + "_" + counter++
    //
    // Dla generatora prefiks doklada compiler::expandStreamGenerators(), bo nazwa pola ma
    // pochodzic od nazwy INSTANCJI (`cell$0_0`), a nie od nazwy szablonu (`cell_0`). Tylko
    // wtedy plan z generatora jest nie do odroznienia od recznie rozpisanych SELECT-ow.
    if (qry.generatorSize == query::notAGenerator) {
      for (auto &i : qry.lSchema) {
        if ((i.field_.rname).starts_with("_")) (i.field_.rname) = ctx->stream_name->getText() + i.field_.rname;
      }
    }

    qry.id = ctx->stream_name->getText();

    // Blad planu, nie abort(): `xqry -a` z ta nazwa konczyl dzialajacy serwer SIGABRT-em.
    if (qry.id == constants::Reserved_id_oob)
      reportSemanticError(std::string(constants::Reserved_id_oob) + " is reserved stream name");

    qry.lProgram = program;
    // Domyslnosc jest w planie, bo plik moze byc parsowany po jednej instrukcji.
    // Jawna polityka SELECT wygrywa; DECLARE nie dziedziczy tego ustawienia.
    const bool inheritVolatile = coreInstance.exists(":DEFAULT") && ctx->PERSISTENT() == nullptr && ctx->STORAGE() == nullptr;
    // Samo `RETENTION n` (juz w policy.second) jest rozmiarem pierscienia, jak przy `STORAGE MEMORY`.
    // Do 2026-09-27 VOLATILE nadpisywal je jedynka, wiec RETENTION ginelo bez slowa (decyzja P4).
    if (ctx->VOLATILE() != nullptr || inheritVolatile) {
      qry.policy = std::make_pair("MEMORY", std::max<size_t>(qry.policy.second, 1));
    }

    if (ctx->FILE() != nullptr) {
      qry.filename = ctx->file_name->getText();

      // This removes ''
      qry.filename.erase(qry.filename.size() - 1);
      qry.filename.erase(0, 1);

      // Blad planu, nie FatalError - ta sama przyczyna co w exitCoption.
      if (qry.filename.empty())
        reportSemanticError("FILE of stream " + ctx->stream_name->getText() + " requires a non-empty file name");
    }

    if (ctx->STORAGE() != nullptr) {
      qry.storage_policy = ctx->type_name->getText();
      std::ranges::transform(qry.storage_policy, qry.storage_policy.begin(), ::toupper);  // to upper case
      // Gramatyka przyjmuje tu takze slowa, ktore profilem nie sa (patrz select_statement w RQL.g4) -
      // po to, zeby odmowa nazwala strumien i profile, zamiast bledu skladni o dyrektywie STORAGE.
      // Rozstrzyga typ tokenu, nie tekst: `Direct` jako ID nie moze stac sie profilem przez toupper,
      // bo profile maja tylko dwie pisownie, jak kazde slowo kluczowe.
      const auto tokenType = ctx->type_name->getType();
      if (tokenType != RQLParser::TYPE_PROFILE && tokenType != RQLParser::DEFAULT) {
        const bool sourceKind = tokenType == RQLParser::DEVICE || tokenType == RQLParser::BINFILE ||
                                tokenType == RQLParser::TEXTFILE || qry.storage_policy == "TEXTSOURCE";
        reportSemanticError("STORAGE " + ctx->type_name->getText() + " of stream " + ctx->stream_name->getText() +
                            " is not a storage profile" + (sourceKind ? " but a source kind of DECLARE" : "") +
                            "; use DEFAULT, MEMORY, DIRECT, POSIX, POSIXSHD or GENERIC");
      }
    }
    if (ctx->PERSISTENT() != nullptr && qry.storage_policy == "MEMORY")
      reportSemanticError("PERSISTENT conflicts with STORAGE MEMORY");
    // `STORAGE MEMORY` to pierscien w RAM, jak VOLATILE. Do 2026-09-27 polityka zostawala
    // ("DEFAULT", n): bez RETENTION deskryptor nie dostawal RETMEMORY, wiec memoryFile nie mial granicy
    // i rosl o rekord na takt do wyczerpania pamieci; z `RETENTION n` dostawal TYPE DEFAULT i dane szly
    // na DYSK. Pojemnosc to co najmniej 1 - reszte, jak dla VOLATILE, dobiera kompilator.
    if (qry.storage_policy == "MEMORY" && qry.policy.first != "MEMORY")
      qry.policy = std::make_pair("MEMORY", std::max<size_t>(qry.policy.second, 1));
    // Samo `RETENTION n` to rozmiar pierscienia MEMORY. Magazyn plikowy liczy retencje w segmentach,
    // a do 2026-09-27 zostawala tu polityka ("DEFAULT", n): deskryptor dostawal TYPE DEFAULT zamiast
    // STORAGE z planu i zadnej retencji - plik rosl bez granicy, `STORAGE DIRECT` konczyl jako DEFAULT
    // z .shadow (decyzja D7).
    if (qry.policy.first != "MEMORY" && qry.policy.second != 0) {
      const std::string capacity = std::to_string(qry.policy.second);
      const std::string hint =
          (qry.storage_policy == "DEFAULT" || qry.storage_policy == "DIRECT")
              ? qry.storage_policy + " storage on disk keeps segments: write RETENTION " + capacity + " <segments>"
              : qry.storage_policy + " storage has no retention: use STORAGE DEFAULT or DIRECT with RETENTION " + capacity +
                    " <segments>";
      reportSemanticError("RETENTION " + capacity + " on stream " + qry.id + " sets only the size of a MEMORY ring; " + hint);
    }
    // Lustro powyzszego: segmenty na dysku przy magazynie w pamieci. memoryFile czyta tylko RETMEMORY,
    // wiec `RETENTION c s` bylo tu ignorowane bez slowa (decyzja P4).
    if (qry.policy.first == "MEMORY" && !qry.retention.noRetention()) {
      const std::string capacity = std::to_string(qry.retention.capacity);
      std::string owner          = "STORAGE MEMORY";
      std::string onDisk         = "use STORAGE DEFAULT or DIRECT";
      if (ctx->VOLATILE() != nullptr) {
        owner  = "VOLATILE";
        onDisk = "drop VOLATILE";
      } else if (inheritVolatile) {
        owner  = "DEFAULT VOLATILE";
        onDisk = "add PERSISTENT";
      }
      reportSemanticError("RETENTION " + capacity + " " + std::to_string(qry.retention.segments) + " on stream " + qry.id +
                          " sets segments on disk, but " + owner + " keeps the stream in memory: write RETENTION " + capacity +
                          " for a MEMORY ring, or " + onDisk + " to keep segments on disk");
    }

    coreInstance.push_back(qry);
    program.clear();
    qry.reset();
    qry.storage_policy = "DEFAULT";
    fieldCount         = 0;
  }

  /// Pojemnosc 0 odrzucamy w obu postaciach. Z segmentami padala przy pierwszym zapisie
  /// (groupFile::write), a `RETENTION 0` i `RETENTION 0 0` nie robily nic, bez slowa (#308).
  /// Segmenty 0 zostaja legalne - znacza "bez limitu segmentow".
  void exitRetention(RQLParser::RetentionContext *ctx) override {
    if (ctx->segments != nullptr) {
      // retention {capacity} !{segments}
      qry.retention = std::pair<int, int>(                  //
          bounded("RETENTION segments", ctx->segments, 0),  //
          bounded("RETENTION capacity", ctx->capacity, 1));
    } else {
      // retention {capacity} - note: segments is optional but capacity is required
      qry.policy.second = bounded("RETENTION capacity", ctx->capacity, 1);
    }
  }

  void exitRulez(RQLParser::RulezContext *ctx) override {
    const std::string stream_name(ctx->stream_name->getText());
    const std::string rule_name(ctx->name->getText());

    if (const std::string error = buildRule(stream_name, rule_name); !error.empty()) reportSemanticError(error);

    program.clear();
    dump_left      = 0;
    dump_right     = 0;
    dump_retention = 0;
    systemCommand.clear();
    setTarget = 0;
    setValue.clear();
    setPosition.clear();
    ruleCondition.clear();
    actionType = rule::UNKNOWN_ACTION;
    qry.reset();
    fieldCount = 0;
  }

 private:
  /// Czy tuz PRZED podana liczba stoi w zapisie znak minus.
  ///
  /// Znak jest w gramatyce osobnym, OPCJONALNYM dzieckiem (`'-'? DECIMAL`), wiec numery pozycji
  /// przesuwaja sie razem z jego obecnoscia: `DUMP -5 TO 5` ma piecioro dzieci, `DUMP 5 TO 5` -
  /// czworo. Odczyt ze stalej pozycji children[4] wychodzil w tym drugim przypadku poza wektor:
  /// w Debug konczylo sie to asercja biblioteki standardowej, w Release odczytem spoza zakresu,
  /// a z kanalu ad-hoc - smiercia serwera po `DO DUMP 5 TO 5`. Dlatego pytamy o sasiada samej
  /// liczby, zamiast liczyc pozycje z gory.
  static bool negatedBefore(RQLParser::DumppartContext *ctx, const antlr4::tree::ParseTree *number) {
    for (size_t i = 1; i < ctx->children.size(); ++i) {
      if (ctx->children[i] != number) continue;
      return ctx->children[i - 1]->getText() == "-";
    }
    return false;
  }

 public:
  /// Granice zakresu siegaja historii strumienia, a RETENTION to liczba jednoczesnych zadan zrzutu,
  /// z ktorych kazde trzyma otwarty deskryptor pliku - stad granice z rdb/sizeLimits.hpp (A2 M11).
  void exitDumppart(RQLParser::DumppartContext *ctx) override {
    actionType = rule::DUMP;
    dump_left =
        boundedSigned("DUMP range bound", ctx->step_back, negatedBefore(ctx, ctx->step_back), 0, rdb::limits::kMaxHistoryReach);
    dump_right = boundedSigned("DUMP range bound", ctx->step_forward, negatedBefore(ctx, ctx->step_forward), 0,
                               rdb::limits::kMaxHistoryReach);

    if (ctx->rule_retnetion != nullptr)
      dump_retention = bounded("DUMP RETENTION", ctx->rule_retnetion, 0, rdb::limits::kMaxDumpRetention);
    else
      dump_retention = 0;  // Default: no retention
  }

  void exitSystempart(RQLParser::SystempartContext *ctx) override {
    actionType    = rule::SYSTEM;
    systemCommand = ctx->syscmd->getText();
    // This removes ''
    systemCommand.erase(systemCommand.size() - 1);
    systemCommand.erase(0, 1);
  }

  /// `DO SET ?NAZWA = wyrazenie` (#531, etap B). Cel musi byc zmienna VAR: stala LET jest podstawiana
  /// w parserze i nie ma czego ustawiac, a nazwa niezadeklarowana to ta sama odmowa co przy odczycie.
  /// Prawa strona to program zebrany przez `expression_factor` - odczyty `?VAR` sa w nim juz tokenami
  /// PUSH_VAR (exitExpConst). Typ prawej strony wobec typu zmiennej sprawdza kompilator (D4).
  ///
  /// Wyjatek (#546, O3): prawa strona bedaca JEDNYM literalem albo JEDNA stala LET przechodzi
  /// konwersje do typu zmiennej jak literal deklaracji (convertLiteral), z tekstu, a nie z wartosci
  /// tokenu - `DO SET ?r = 0.1` daje dokladnie 1/10. Plan dotad przyjmowany wyniku nie zmienia: literal
  /// typu zmiennej konwertuje sie na te sama wartosc, a kazdy inny byl odmowa D4.
  void exitSetpart(RQLParser::SetpartContext *ctx) override {
    setValue = program;
    program.clear();
    const std::string deferred = std::exchange(deferredSetValueError_, {});
    const auto literal         = wholeSetLiteral(ctx);
    if (!literal && !deferred.empty()) reportSemanticError(deferred);
    const antlr4::Token *ref = ctx->target;
    const auto found         = constants_.find(ref->getText().substr(1));
    if (found == constants_.end()) {
      reportSemanticError(position(ref) + ": variable " + ref->getText() +
                          " in DO SET is not declared; VAR must precede its first use");
      return;
    }
    if (!found->second.variable) {
      reportSemanticError(position(ref) + ": constant " + ref->getText() +
                          " cannot be the target of DO SET; declare it with VAR");
      return;
    }
    found->second.used = true;
    setTarget          = *found->second.variable;
    setPosition        = position(ref);
    actionType         = rule::SET;
    if (!literal) return;
    const auto type  = static_cast<rdb::descFld>(coreInstance.variables.at(setTarget).initial.index());
    const auto value = convertLiteral(*literal, type);
    if (!value) {
      reportSemanticError(position(ref) + ": value " + ctx->value->getText() +
                          (literal->text != ctx->value->getText() ? " = " + literal->text : std::string()) + " in DO SET " +
                          ref->getText() + " is out of range for " + std::string(rdb::GetStringdescFld(type)));
      return;
    }
    setValue = {token(PUSH_VAL, *value)};
  }

  /// Prawa strona SET jako literal do konwersji (#546, O3), gdy jest nia jeden literal calkowity albo
  /// dziesietny, takze ujemny, albo jedna stala LET; inaczej nullopt. Nawias i ulamek `1/4` to juz
  /// wyrazenie. Drzewo jest tu kompletne, wiec `ctx->value` to korzen wyrazenia po przepieciach.
  std::optional<RqlConstant> wholeSetLiteral(RQLParser::SetpartContext *ctx) const {
    auto *whole = dynamic_cast<RQLParser::ExpTermContext *>(ctx->value);
    if (whole == nullptr) return std::nullopt;
    auto *leaf = whole->term();
    if (dynamic_cast<RQLParser::ExpDecContext *>(leaf) != nullptr)
      return RqlConstant{.kind = RqlConstant::Kind::integer, .text = leaf->getText()};
    if (dynamic_cast<RQLParser::ExpFloatContext *>(leaf) != nullptr)
      return RqlConstant{.kind = RqlConstant::Kind::decimal, .text = leaf->getText()};
    auto *reference = dynamic_cast<RQLParser::ExpConstContext *>(leaf);
    if (reference == nullptr) return std::nullopt;
    const auto found = constants_.find(reference->CONST_REF()->getText().substr(1));
    if (found == constants_.end() || found->second.variable) return std::nullopt;
    return reference->MINUS() != nullptr ? negatedLiteral(found->second) : found->second;
  }

  /// Wpis deklaracji `LET` albo `VAR` po kontroli nazwy i literalu, albo nullopt po zgloszonej odmowie.
  /// Nazwa rozroznia wielkosc liter jak kazdy ID; `$` jest w ID legalny, ale nie w nazwie, bo token
  /// odwolania `?NAZWA` go nie obejmuje. LET i VAR dziela przestrzen nazw (#531, D5), wiec kolizja
  /// miedzy formami jest taka sama odmowa jak powtorzenie jednej z nich.
  ///
  /// Literal calkowity sprawdza tu zakres int tylko wtedy, gdy typ bierze sie z literalu
  /// (`literalTyped`); przy jawnym typie VAR i LET zakres sprawdza convertLiteral, bo UINT siega dalej.
  std::optional<RqlConstant> declaration(const antlr4::Token *nameToken, RQLParser::Let_valueContext *value,
                                         const std::string &kind, const bool literalTyped = true) {
    const std::string name  = nameToken->getText();
    const std::string where = position(nameToken);
    if (name.find('$') != std::string::npos) {
      reportSemanticError(where + ": " + kind + " name " + name + " must not contain '$'");
      return std::nullopt;
    }
    if (const auto found = constants_.find(name); found != constants_.end()) {
      const std::string existing = found->second.variable ? "variable" : "constant";
      reportSemanticError(where + ": " + kind + " ?" + name + " is already declared" +
                          (existing != kind ? " as " + existing : "") + " on line " + std::to_string(found->second.line));
      return std::nullopt;
    }
    RqlConstant constant{.text = value->getText(), .line = firstLine_ + nameToken->getLine() - 1};
    const auto outOfRange = [&](const std::string &text) {
      reportSemanticError(where + ": value " + text + " of " + kind + " ?" + name + " is out of range");
    };
    if (value->FLOAT() != nullptr) {
      constant.kind = RqlConstant::Kind::decimal;
      if (!parseLiteral<double>(value->FLOAT()->getText())) {
        outOfRange(constant.text);
        return std::nullopt;
      }
    } else if (value->DIVIDE() != nullptr) {
      constant.kind  = RqlConstant::Kind::fraction;
      const auto nom = parseLiteral<int>(value->nom->getText());
      const auto den = parseLiteral<int>(value->den->getText());
      if (!nom || !den) {
        outOfRange(nom ? value->den->getText() : value->nom->getText());
        return std::nullopt;
      }
      if (*den == 0) {
        reportSemanticError(where + ": fraction " + constant.text + " of " + kind + " ?" + name + " has a zero denominator");
        return std::nullopt;
      }
      constant.nom = value->sign != nullptr ? -*nom : *nom;
      constant.den = *den;
    } else if (literalTyped) {
      // Tekst niesie znak, wiec std::stoi przyjmuje takze najmniejsza wartosc int.
      const auto integer = parseLiteral<int>(constant.text);
      if (!integer) {
        outOfRange(constant.text);
        return std::nullopt;
      }
      constant.integer = *integer;
    }
    return constant;
  }

  /// Literal deklaracji z jawnym typem jako wartosc tego typu (#546 H3, #547 L3) albo nullopt po
  /// zgloszonej odmowie. Jedna konwersja i jeden komunikat dla `VAR` i `LET`.
  std::optional<rdb::descFldVT> annotatedValue(const antlr4::Token *nameToken, const RqlConstant &declared,
                                               const rdb::descFld type, const std::string &kind) {
    auto value = convertLiteral(declared, type);
    if (!value)
      reportSemanticError(position(nameToken) + ": value " + declared.text + " of " + kind + " ?" + nameToken->getText() +
                          " is out of range for " + std::string(rdb::GetStringdescFld(type)));
    return value;
  }

  /// `LET NAZWA = wartosc` (#440): wpis do tablicy stalych planu, bez zadnego sladu w coreInstance.
  /// Jawny typ `LET NAZWA : TYP = literal` (#547) przechodzi konwersje L3 juz tutaj, wiec odmowa
  /// wskazuje deklaracje; wartosc dla wyrazenia liczy kazde odwolanie z tekstu (L4).
  void exitLet(RQLParser::LetContext *ctx) override {
    auto constant = declaration(ctx->name, ctx->let_value(), "constant", ctx->var_type() == nullptr);
    if (!constant) return;
    if (ctx->var_type() != nullptr) {
      const rdb::descFld type = declaredType(ctx->var_type());
      const auto value        = annotatedValue(ctx->name, *constant, type, "constant");
      if (!value) return;
      constant->type = type;
      if (const auto *integer = std::get_if<int>(&*value)) constant->integer = *integer;
    }
    constants_.emplace(ctx->name->getText(), std::move(*constant));
  }

  /// Typ z adnotacji `VAR NAZWA : TYP` (#546, H2) i `LET NAZWA : TYP` (#547); regula var_type przyjmuje
  /// tylko te piec tokenow.
  [[nodiscard]] rdb::descFld declaredType(RQLParser::Var_typeContext *ctx) {
    switch (ctx->getStart()->getType()) {
      case RQLParser::INTEGER_T:
        return rdb::INTEGER;
      case RQLParser::UNSIGNED_T:
        return rdb::UINT;
      case RQLParser::FLOAT_T:
        return rdb::FLOAT;
      case RQLParser::DOUBLE_T:
        return rdb::DOUBLE;
      case RQLParser::RATIONAL_T:
        return rdb::RATIONAL;
      default:
        abortInternal(fmt::format("RQLParser::declaredType: unknown variable type '{}'", ctx->getText()));
    }
  }

  /// `VAR NAZWA = wartosc` (#531): wpis w tej samej tablicy co LET oraz deklaracja w planie, z ktorej
  /// dataModel buduje wartosc biezaca (D6). Typ zmiennej to typ literalu w wyrazeniu (D4): calkowity
  /// INTEGER, dziesietny FLOAT - jak exitExpFloat, wiec plan z VAR bez SET liczy to samo co plan z LET -
  /// a ulamek, ktorego wyrazenie literalem nie zapisze, RATIONAL. Jawny typ `VAR NAZWA : TYP = literal`
  /// (#546) zastepuje typ literalu, a literal przechodzi konwersje H3 (convertLiteral).
  void exitVar(RQLParser::VarContext *ctx) override {
    auto variable = declaration(ctx->name, ctx->let_value(), "variable", ctx->var_type() == nullptr);
    if (!variable) return;
    rdb::descFldVT initial;
    if (ctx->var_type() != nullptr) {
      auto value = annotatedValue(ctx->name, *variable, declaredType(ctx->var_type()), "variable");
      if (!value) return;
      initial = std::move(*value);
    } else
      switch (variable->kind) {
        case RqlConstant::Kind::integer:
          initial = variable->integer;
          break;
        case RqlConstant::Kind::decimal: {
          // declaration() sprawdzil zakres double; FLOAT ma wezszy, jak literal w wyrazeniu.
          const auto value = parseLiteral<float>(variable->text);
          if (!value) {
            reportSemanticError(position(ctx->name) + ": value " + variable->text + " of variable ?" + ctx->name->getText() +
                                " is out of range");
            return;
          }
          initial = *value;
        } break;
        case RqlConstant::Kind::fraction:
          initial = boost::rational<int>(variable->nom, variable->den);
          break;
      }
    variable->variable = coreInstance.variables.size();
    coreInstance.variables.push_back({.name = ctx->name->getText(), .initial = std::move(initial), .line = variable->line});
    constants_.emplace(ctx->name->getText(), std::move(*variable));
  }

  void exitDefaultOption(RQLParser::DefaultOptionContext *ctx) override {
    if (coreInstance.exists(":DEFAULT")) {
      reportSemanticError("DEFAULT VOLATILE may occur only once");
      return;
    }
    if (std::ranges::any_of(coreInstance, [](const query &q) { return !q.isCompilerDirective(); })) {
      reportSemanticError("DEFAULT VOLATILE must precede DECLARE, SELECT and RULE");
      return;
    }
    query option;
    option.id       = ":DEFAULT";
    option.filename = "VOLATILE";
    coreInstance.push_back(option);
  }

  void exitCoption(RQLParser::CoptionContext *ctx) override {
    qry.id = ":" + ctx->directive->getText();
    std::ranges::transform(qry.id, qry.id.begin(), ::toupper);  // to upper case
    qry.filename = ctx->value->getText();

    // This removes ''
    qry.filename.erase(qry.filename.size() - 1);
    qry.filename.erase(0, 1);

    // Blad semantyczny, nie FatalError: tym samym parserem idzie kanal ad-hoc i `xqry --reset`,
    // czyli tekst obcy wykonywany w procesie DZIALAJACEGO serwera. FatalError konczyl tam cala
    // instancje - `xqry -a "STORAGE ''"` wystarczalo. Stan listenera sprzatamy tak samo w obu
    // galeziach, bo parser po bledzie semantycznym idzie dalej przez kolejne instrukcje.
    std::string upperValue(qry.filename);
    std::ranges::transform(upperValue, upperValue.begin(), ::toupper);
    if (qry.filename.empty()) {
      reportSemanticError("directive " + qry.id.substr(1) + " requires a non-empty value");
    } else if (qry.id == ":SUBSTRAT" && !rdb::isWritableType(upperValue)) {
      // Do #346 wartosc szla bez kontroli: `SUBSTRAT 'device'` dawal posrednim wezlom akcesor
      // tylko do odczytu i FatalError przy pierwszym zapisie, `SUBSTRAT 'foo'` - FatalError
      // nieznanego typu przy budowie modelu. `-c` przepuszczal oba. Wielkosc liter jak
      // w compiler::extractIntermediateStreams(), ktory sklada wartosc do wielkich liter.
      reportSemanticError("SUBSTRAT '" + qry.filename +
                          "' is not a storage profile; use DEFAULT, MEMORY, DIRECT, POSIX, POSIXSHD or GENERIC");
    } else {
      // Add / at the end of path, if not present in case of STORAGE
      if (qry.id == ":STORAGE" && qry.filename[qry.filename.size() - 1] != '/') qry.filename.push_back('/');

      coreInstance.push_back(qry);
    }
    program.clear();
    qry.reset();
    fieldCount = 0;
  }

  /// Przesuniecie o N rekordow to N rekordow historii zrodla (A2 M11).
  void exitSExpTimeMove(RQLParser::SExpTimeMoveContext *ctx) override {
    recpToken(STREAM_TIMEMOVE, bounded("time shift", ctx->int_const(), 0, rdb::limits::kMaxHistoryReach));
  }

  /// Nazwa strumienia. Pozostale alternatywy `stream_factor` - `( e )` i wywolanie
  /// reduktora - nie wnosza wlasnego tokenu: ich tresc dolozyly juz wezly nizej.
  ///
  /// Rozroznienie idzie po ctx->ID(), a nie po liczbie dzieci: od chwili, gdy prymitywem
  /// stalo sie takze `stream_fn_call`, JEDNO dziecko maja dwie alternatywy, a `MIN(a)`
  /// wchodzilo tedy z ctx->ID() rownym nullptr.
  void exitStream_factor(RQLParser::Stream_factorContext *ctx) override {
    if (ctx->ID() == nullptr) return;
    // `cell[3]` i `cell[$]` musza wejsc z nawiasem: samo ctx->ID() zgubiloby indeks, a to on
    // wskazuje instancje rodziny. Nazwe fizyczna (`cell$3`) podstawia expandStreamGenerators().
    if (ctx->gen_index() != nullptr)
      program.emplace_back(PUSH_STREAM, resolvedText(*ctx, "stream index"));
    else
      program.emplace_back(PUSH_STREAM, ctx->ID()->getText());
  }

  void exitSelectListFullscan(RQLParser::SelectListFullscanContext *ctx) override {
    recpToken(PUSH_TSCAN, ctx->getText());
    qry.lSchema.emplace_back(rdb::rField(/*Field_*/ "_" + boost::lexical_cast<std::string>(fieldCount++), 4, 1, rdb::INTEGER),
                             program);
    program.clear();
  }

  void exitLogicExpression(RQLParser::LogicExpressionContext *ctx) override {
    ruleCondition = program;
    program.clear();
  }

  void exitExpression(RQLParser::ExpressionContext *ctx) override {
    // SENTINEL, nie rozstrzygniecie. Publiczny ksztalt pola ustala compiler::inferFieldShapes()
    // z calego programu ONP, kiedy odwolania do pol i agregaty okienne sa juz rozwiazane.
    // Parser zna wtedy wylacznie wlasne tokeny: schematow obcych strumieni na tym etapie nie
    // ma i miec nie moze, wiec `SELECT source[0]` jest dla niego nieodroznialne od `SELECT 1`.
    //
    // Do 2026-09-11 stalo tu jeszcze rozpoznawanie konwersji po OSTATNIM tokenie programu
    // (`to_float` i `to_double`). Regula trafiala w `to_double(k)` i chybiala we wszystkim,
    // co po konwersji jeszcze cokolwiek liczy: `to_float('2.5') * 2` konczy sie tokenem
    // MULTIPLY, wiec pole wychodzilo `INTEGER` mimo wartosci zmiennoprzecinkowej
    // (pozycja 16 w paper-arXiv/debs/done/requested.md, granica 2). Wnioskowanie po ostatnim tokenie
    // nie daje sie na to naprawic - zastepuje je przejscie po calym programie.
    auto outType = rdb::INTEGER;
    int outLen   = 4;
    int outArr   = 1;

    // Napis zostaje TUTAJ, bo jego szerokosc bierze sie z literalow i deklaracji `to_string`,
    // czyli z rzeczy, ktore parser widzi w calosci. Jest to nadal tylko wartosc poczatkowa:
    // inferFieldShapes() liczy ja ponownie tym samym zestawem regul, juz ze znajomoscia pol
    // zrodlowych (`SELECT txt` nad polem `STRING[8]`).
    const auto stringWidth =
        inferStringWidth(program, [](const std::string &, int) -> std::optional<fieldShape> { return std::nullopt; });

    if (stringWidth.has_value()) {
      outType = rdb::STRING;
      outLen  = 1;
      outArr  = *stringWidth;
    }
    qry.lSchema.emplace_back(
        rdb::rField(/*Field_*/ "_" + boost::lexical_cast<std::string>(fieldCount++), outLen, outArr, outType), program);
    program.clear();
  }

  void exitTypeString(RQLParser::TypeStringContext *ctx) override {
    fType     = rdb::STRING;
    fTypeSize = sizeof(uint8_t);
  }

  void exitTypeByte(RQLParser::TypeByteContext *ctx) override {
    fType     = rdb::BYTE;
    fTypeSize = sizeof(uint8_t);
  }
  void exitTypeInt(RQLParser::TypeIntContext *ctx) override {
    fType     = rdb::INTEGER;
    fTypeSize = sizeof(int);
  }
  void exitTypeUnsigned(RQLParser::TypeUnsignedContext *ctx) override {
    fType     = rdb::UINT;
    fTypeSize = sizeof(unsigned);
  }
  void exitTypeFloat(RQLParser::TypeFloatContext *ctx) override {
    fType     = rdb::FLOAT;
    fTypeSize = sizeof(float);
  }
  void exitTypeDouble(RQLParser::TypeDoubleContext *ctx) override {
    fType     = rdb::DOUBLE;
    fTypeSize = sizeof(double);
  }

  void exitSingleDeclaration(RQLParser::SingleDeclarationContext *ctx) override {
    auto fTypeSizeArray = 1;  // Default:1
    // Ta sama granica obowiazuje w gramatyce DESC - .desc czyta takze serwer (A2 M11).
    if (ctx->type_size != nullptr) fTypeSizeArray = bounded("field size", ctx->type_size, 1, rdb::limits::kMaxFieldLength);
    std::list<token> emptyProgram;
    qry.lSchema.emplace_back(rdb::rField(ctx->ID()->getText(), fTypeSize, fTypeSizeArray, fType), emptyProgram);
    fType = rdb::BYTE;
  }
};

namespace {

std::tuple<std::string, std::string, std::string> parseRqlText(qTree &coreInstance, const std::string &inlet,
                                                               std::vector<std::string> &statementKeywords, size_t firstLine,
                                                               std::string_view sourceFile, RqlConstants &constants) {
  statementKeywords.clear();
  ANTLRInputStream input(inlet);
  // Create a lexer which scans the input stream
  // to create a token stream.
  RQLLexer lexer(&input);
  CommonTokenStream tokens(&lexer);
  // Create a parser which parses the token stream
  // to create a parse tree.
  RQLParser parser(&tokens);
  // Oba listenery bledow potrzebuja parsera (abortParse), wiec powstaja po nim - i przed nim
  // sa niszczone, czyli w chwili, gdy nikt juz do nich nie siega.
  LexerErrorListener lexerErrorListener(parser, firstLine, sourceFile);
  lexer.removeErrorListeners();
  lexer.addErrorListener(&lexerErrorListener);
  ParserErrorListener parserErrorListener(parser, firstLine, sourceFile);
  ParserListener parserListener(coreInstance, parser, firstLine, constants);
  parser.removeParseListeners();
  parser.removeErrorListeners();
  parser.addErrorListener(&parserErrorListener);
  parser.addParseListener(&parserListener);

  // Powod wczesnego powrotu, a nie ogladania drzewa po bledzie: patrz RQLSyntaxError.
  // Komunikat wypisal juz listener, a coreInstance moze zostac czesciowo zmieniony -
  // wolajacy odrzuca wtedy caly plan (launcher) albo cala kopie planu (executorsm::getAdHoc).
  tree::ParseTree *tree = nullptr;
  try {
    tree = parser.prog();
  } catch (const RQLSyntaxError &e) {
    // Tresc bledu wraca ta sama droga co blad semantyczny - statusem. Bez tego operator
    // dostawal samo "Fail", a zdanie nazywajace przyczyne zostawalo na stderr PROCESU
    // SERWERA, czyli w journalu maszyny, gdzie autora zapytania nie ma.
    // Slowo kluczowe pozostaje "UNRECOGNIZED": opiera sie na tym executorsm::getAdHoc,
    // ktory kontroluje status PRZED slowem kluczowym.
    return {e.message, "UNRECOGNIZED", ""};
  }

  for (const auto *child : tree->children) {
    if (child->children.empty()) continue;  // EOF
    std::string keyword = child->children[0]->getText();
    std::ranges::transform(keyword, keyword.begin(), ::toupper);
    statementKeywords.push_back(std::move(keyword));
  }

  const std::string firsttoken = statementKeywords.empty() ? "UNRECOGNIZED" : statementKeywords.front();

  std::string streamName;  // tree->children[1]->children[0]->getText();
  if (!tree->children.empty()) {
    if (auto *selectCtx = dynamic_cast<RQLParser::SelectContext *>(tree->children[0])) {
      streamName = selectCtx->stream_name->getText();
    } else if (auto *declareCtx = dynamic_cast<RQLParser::DeclareContext *>(tree->children[0])) {
      streamName = declareCtx->stream_name->getText();
    } else if (auto *ruleCtx = dynamic_cast<RQLParser::RulezContext *>(tree->children[0])) {
      streamName = ruleCtx->stream_name->getText();
    }
  }
  // Blad semantyczny wraca ta sama droga co skladniowy - wolajacy (launcher albo
  // executorsm::getAdHoc) ma jedno miejsce, w ktorym odrzuca plan lub kopie planu.
  // Nazwa strumienia i slowo kluczowe ida z nim, zeby komunikat wskazywal instrukcje.
  if (!parserListener.semanticError().empty()) return {parserListener.semanticError(), firsttoken, streamName};

  return {"OK", firsttoken, streamName};
}

}  // namespace

/// GRANICA WYSPY WYJATKOW (RDB_NOEXCEPT_CHECK, korzen CMakeLists.txt). Ten plik jedyny w
/// retractorcore ma wyjatki, bo steruje wygenerowanym parserem ANTLR, ktory przerywa parsowanie
/// rzutem - i zaden wyjatek nie moze go opuscic: wolajacy (launcher, planSource, executorsmAdHoc,
/// Engine) nie obsluguja wyjatkow, a kontrola kompiluje ich bez nich. Bledy
/// skladni i semantyki wracaja statusem jak dotad; zlamany niezmiennik listenera (abortInternal)
/// i wszystko, co rzuci sam runtime ANTLR, wraca statusem z przedrostkiem kInternalCompilerError,
/// ktory wolajacy odrozniaja od bledu planu.
std::tuple<std::string, std::string, std::string> parserRQLString(qTree &coreInstance, const std::string &inlet,
                                                                  std::vector<std::string> &statementKeywords, size_t firstLine,
                                                                  std::string_view sourceFile, RqlConstants &constants) {
  try {
    return parseRqlText(coreInstance, inlet, statementKeywords, firstLine, sourceFile, constants);
  } catch (const RQLInternalError &error) {
    return {std::string(kInternalCompilerError) + error.message, "UNRECOGNIZED", ""};
  } catch (const std::exception &error) {
    return {std::string(kInternalCompilerError) + "RQL parser: " + error.what(), "UNRECOGNIZED", ""};
  } catch (...) {
    return {std::string(kInternalCompilerError) + "RQL parser: unknown failure", "UNRECOGNIZED", ""};
  }
}

std::tuple<std::string, std::string, std::string> parserRQLString(qTree &coreInstance, const std::string &inlet,
                                                                  std::vector<std::string> &statementKeywords, size_t firstLine,
                                                                  std::string_view sourceFile) {
  RqlConstants portionOnly;
  return parserRQLString(coreInstance, inlet, statementKeywords, firstLine, sourceFile, portionOnly);
}

std::tuple<std::string, std::string, std::string> parserRQLString(qTree &coreInstance, const std::string &inlet,
                                                                  std::vector<std::string> &statementKeywords) {
  return parserRQLString(coreInstance, inlet, statementKeywords, 1);
}

std::tuple<std::string, std::string, std::string> parserRQLString(qTree &coreInstance, const std::string &inlet) {
  std::vector<std::string> ignoredKeywords;
  return parserRQLString(coreInstance, inlet, ignoredKeywords, 1);
}

/// Wpis zmiennej niesie tylko indeks i wiersz: parser rozpoznaje zmienna po `variable`, zanim
/// siegnie po rodzaj i tekst literalu, ktore maja znaczenie wylacznie dla stalej LET.
RqlConstants planVariableNames(const qTree &plan) {
  RqlConstants names;
  for (size_t i = 0; i < plan.variables.size(); ++i)
    names.emplace(plan.variables[i].name, RqlConstant{.line = plan.variables[i].line, .variable = i});
  return names;
}

/// Wiersze logiczne pliku RQL: komentarze usuniete, kontynuacje `\\` sklejone.
///
/// Komentarz `#` jest obslugiwany TUTAJ, a nie w lekserze, i zajmuje CALY wiersz. Lekser
/// zna `#` wylacznie jako operator przeplotu, wiec `FROM a # b` jest przeplotem niezaleznie
/// od spacji - do 2026-08-29 regula leksera `'# '` zjadala taki zapis do `FROM a` i plan
/// kompilowal sie po cichu bez `b`. Komentarz konczacy wiersz zapisuje sie `//`.
///
/// Warunek patrzy na pierwszy NIEBIALY znak, bo wcieta linia komentarza szla dotad do
/// leksera i lapala ja wlasnie usunieta regula.
///
/// Z kazda instrukcja wraca numer wiersza PLIKU, na ktorym sie zaczyna. Bez tego numeru
/// blad skladni wskazywal wiersz liczony wewnatrz pojedynczej instrukcji, czyli praktycznie
/// zawsze 1 - pozycja, ktorej w pliku planu nie da sie odnalezc. Kotwica jest pierwszym
/// wierszem instrukcji, bo kontynuacje `\\` sa sklejane w jeden wiersz logiczny.
std::vector<std::pair<std::string, size_t>> readLogicalLines(std::istream &file) {
  std::vector<std::pair<std::string, size_t>> result;
  std::string line;
  std::string accumulated;
  size_t physicalLine         = 0;
  size_t accumulatedFirstLine = 0;  // 0 znaczy: instrukcja jeszcze sie nie zaczela
  while (std::getline(file, line)) {
    ++physicalLine;
    const auto firstVisible = line.find_first_not_of(" \t\r");
    if (firstVisible == std::string::npos || line[firstVisible] == '#') continue;
    if (accumulatedFirstLine == 0) accumulatedFirstLine = physicalLine;
    if (line.back() == '\\') {
      accumulated += line.substr(0, line.size() - 1) + ' ';
      continue;
    }
    accumulated += line;
    result.emplace_back(std::move(accumulated), accumulatedFirstLine);
    accumulated          = {};
    accumulatedFirstLine = 0;
  }
  return result;
}

std::string parserRQLFile_4Test(qTree &coreInstance, const std::string &sInputFile) {
  std::ifstream file(sInputFile);
  if (!file.is_open()) {
    SPDLOG_ERROR("Error: Unable to open file!");
    return "Unable to open file.";
  }

  std::string status = "Empty file.";
  std::vector<std::string> statementKeywords;
  RqlConstants constants;
  for (const auto &[stmt, firstLine] : readLogicalLines(file)) {
    auto [result, first_keyword, stream_name] =
        parserRQLString(coreInstance, stmt, statementKeywords, firstLine, sInputFile, constants);
    status = result;
    if (status != "OK") {
      SPDLOG_ERROR("Error: Parsing failed on {}.\n{}", first_keyword, stmt);
      return status;
    }
  }

  return status;
}
