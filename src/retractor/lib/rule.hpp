#pragma once

#include <cstdint>
#include <list>
#include <optional>
#include <string>
#include <utility>

#include "token.hpp"

/// @requirements-exempt rule: Opis warunku i akcji reguly; konstruktor jedynie zapisuje jej dane.
struct rule {
  std::string name;
  std::list<token> condition;

  enum actionType : std::uint8_t { UNKNOWN_ACTION, DUMP, SYSTEM, SET } action{UNKNOWN_ACTION};

  std::pair<long int, long int> dumpRange{std::make_pair(0, 0)};
  size_t dump_retention{0};

  std::string systemCommand;

  /// Akcja SET (#531, etap B): indeks zmiennej celu w qTree::variables i program prawej strony,
  /// liczony na tym samym rekordzie co warunek.
  size_t setTarget{0};
  std::list<token> setValue;

  /// Pozycja reguly w tekscie planu - numer porzadkowy wsrod wszystkich regul planu. Kompilator
  /// sortuje wezly po interwale, wiec kolejnosc wykonania regul nie jest kolejnoscia ich zapisu;
  /// przy kilku zapisach tej samej zmiennej w slocie wygrywa regula o najwiekszym numerze (D3).
  size_t textOrder{0};

  /// `line L:C` celu SET - do komunikatow kompilatora (D4), ktory pozycji w tekscie nie zna.
  std::string setPosition;

  /// Liczba rekordow strumienia, od ktorej regula zaczyna byc oceniana. 0 - czyli regula
  /// z pliku planu - znaczy "od pierwszego rekordu".
  ///
  /// Niezerowa wartosc niesie granice historii reguly dolaczonej w locie (ad-hoc). Silnik
  /// nie wiedzial wczesniej, ze ma dla niej cokolwiek gromadzic, wiec ujemna czesc zakresu
  /// DUMP moze siegac wylacznie rekordow powstalych PO dolaczeniu - rekordy wczesniejsze sa
  /// logicznie niedostepne, nawet jesli nadal leza w magazynie. Regula czeka wiec nieuzbrojona,
  /// az historii po dolaczeniu uzbiera sie tyle, ile zada jej zakres; dopiero wtedy `dumpManager`
  /// siegajacy `abs(dumpRange.first)` rekordow wstecz nie ma jak trafic sprzed tej granicy.
  /// Zrzutow skroconych nie wystawiamy: zakres znaczy to samo, co znaczyl w planie.
  size_t armAtCount{0};

  /// Numer instancji z zapisu `ON rodzina$k` w pliku planu (#760). Przy parsowaniu instancji jeszcze nie ma, wiec regula
  /// wisi na szablonie rodziny, a compiler::expandStreamGenerators() daje ja tylko instancji k i kasuje ten numer.
  /// Pusty dla reguly calej rodziny i zwyklego strumienia.
  std::optional<int> generatorInstance;

  rule(std::string name, std::list<token> condition) : name(std::move(name)), condition(std::move(condition)) {}
};
