#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "fldType.hpp"
#include "ICommand.hpp"

// Argumenty polecen xtrdb. Do 0.1.16 polecenia czytaly je wprost z std::cin: nieudany odczyt konczyl sesje
// po cichu albo dawal 0 (`write abc` nadpisywalo rekord 0), a brakujacy argument polykal nastepne polecenie (#707).
namespace cmdArgs {

/// Funkcja nextWord powinna:
/// - [xtrdb.args.next-word~1] zwracać następne słowo z bieżącej linii wejścia, a gdy linia albo wejście się skończyły, std::nullopt; znak nowej linii zostawiać w wejściu.
std::optional<std::string> nextWord();

/// Funkcja refuse powinna:
/// - [xtrdb.args.refuse~1] wypisywać komunikat odmowy na stdout, pomijać resztę bieżącej linii i zwracać fałsz.
bool refuse(const CommandContext &ctx, std::string_view message);

/// Funkcja integer powinna:
/// - [xtrdb.args.integer~1] zwracać liczbę dziesiętną zapisaną w całym następnym słowie linii, niezależnie od polecenia hex; przy braku słowa, innym zapisie albo przekroczeniu zakresu int64 odmawiać przez refuse i zwracać std::nullopt.
std::optional<std::int64_t> integer(const CommandContext &ctx, std::string_view command, std::string_view what);

/// Funkcja fieldValue powinna:
/// - [xtrdb.args.field-value~1] zwracać wartość zapisaną w całym następnym słowie linii, o ile jest poprawnym zapisem typu pola i mieści się w jego zakresie; po poleceniu hex czytać typy całkowite i RATIONAL szesnastkowo; w pozostałych przypadkach odmawiać przez refuse i zwracać std::nullopt.
std::optional<rdb::descFldVT> fieldValue(const CommandContext &ctx, std::string_view command, rdb::descFld type);

}  // namespace cmdArgs
