#include "cmdArgs.hpp"

#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <iostream>
#include <limits>
#include <print>
#include <system_error>
#include <type_traits>
#include <utility>

#include <boost/rational.hpp>

#include "rdb/payload.hpp"

namespace {

constexpr int kDecimalBase = 10;
constexpr int kHexBase     = 16;

// Liczba ma zajac cale slowo i zmiescic sie w typie - ta sama regula co dla zrodel TEXTFILE (parseAs
// w facctxtsrc.cc, #471). Przedrostek 0x jest dozwolony tylko po `hex`.
template <typename T>
std::optional<T> parseInteger(std::string_view word, const int base) {
  const bool negative = word.starts_with('-');
  if (negative && std::is_unsigned_v<T>) return std::nullopt;
  if (negative || word.starts_with('+')) word.remove_prefix(1);
  if (base == kHexBase && (word.starts_with("0x") || word.starts_with("0X"))) word.remove_prefix(2);
  // Typ bez znaku: from_chars nie przyjmie wtedy drugiego znaku (`+-5`).
  std::uint64_t magnitude = 0;
  const char *last        = word.data() + word.size();
  const auto [end, error] = std::from_chars(word.data(), last, magnitude, base);
  if (error != std::errc{} || end != last || !std::in_range<std::int64_t>(magnitude)) return std::nullopt;
  const auto value = negative ? -static_cast<std::int64_t>(magnitude) : static_cast<std::int64_t>(magnitude);
  if (!std::in_range<T>(value)) return std::nullopt;
  return static_cast<T>(value);
}

// Zapis `licznik/mianownik`, czyli taki, jaki wypisuje `print`. Trzech ulamkow boost::rational nie umie
// znormalizowac - patrz rationalOf w convertTypes.cc.
std::optional<boost::rational<int>> parseRational(const std::string_view word, const int base) {
  const auto slash = word.find('/');
  if (slash == std::string_view::npos) return std::nullopt;
  const auto numerator   = parseInteger<int>(word.substr(0, slash), base);
  const auto denominator = parseInteger<int>(word.substr(slash + 1), base);
  if (!numerator || !denominator) return std::nullopt;
  constexpr int lowest = std::numeric_limits<int>::min();
  if (*denominator == 0 || *denominator == lowest || (*denominator < 0 && *numerator == lowest)) return std::nullopt;
  return boost::rational<int>(*numerator, *denominator);
}

// strtod przyjmuje takze `nan`, `inf` i zapis szesnastkowy, ktore zrodlo TEXTFILE odrzuca. Przekroczenie
// zakresu daje nieskonczonosc.
template <typename T>
std::optional<T> parseReal(const std::string &word) {
  if (word.find_first_not_of("+-.0123456789eE") != std::string::npos) return std::nullopt;
  char *end = nullptr;
  T value{};
  if constexpr (std::is_same_v<T, float>)
    value = std::strtof(word.c_str(), &end);
  else
    value = std::strtod(word.c_str(), &end);
  if (*end != '\0' || std::isinf(value)) return std::nullopt;
  return value;
}

std::optional<rdb::descFldVT> parseValue(const rdb::descFld type, const std::string &word, const int base) {
  switch (type) {
    case rdb::BYTE:
      return parseInteger<std::uint8_t>(word, base);
    case rdb::INTEGER:
      return parseInteger<int>(word, base);
    case rdb::UINT:
      return parseInteger<unsigned>(word, base);
    case rdb::RATIONAL:
      return parseRational(word, base);
    case rdb::FLOAT:
      return parseReal<float>(word);
    case rdb::DOUBLE:
      return parseReal<double>(word);
    case rdb::STRING:
      return word;
    default:
      return std::nullopt;  // gramatyka .desc nie zna innych typow danych
  }
}

}  // namespace

namespace cmdArgs {

std::optional<std::string> nextWord() {
  int next = std::cin.peek();
  while (next != '\n' && std::isspace(next) != 0) {
    std::cin.get();
    next = std::cin.peek();
  }
  if (next == '\n' || next == EOF) return std::nullopt;
  std::string word;
  std::cin >> word;
  return word;
}

bool refuse(const CommandContext &ctx, const std::string_view message) {
  std::print("{}{}\n{}", ctx.colors.RED, message, ctx.colors.RESET);
  // Reszta linii nalezy do odrzuconego polecenia. Jej koniec stoi jeszcze w wejsciu, bo nextWord() go nie bierze.
  std::cin.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
  return false;
}

std::optional<std::int64_t> integer(const CommandContext &ctx, const std::string_view command, const std::string_view what) {
  const auto word = nextWord();
  if (!word) {
    refuse(ctx, std::format("{}: missing {}", command, what));
    return std::nullopt;
  }
  const auto value = parseInteger<std::int64_t>(*word, kDecimalBase);
  if (!value) refuse(ctx, std::format("{}: '{}' is not a valid {}", command, *word, what));
  return value;
}

std::optional<rdb::descFldVT> fieldValue(const CommandContext &ctx, const std::string_view command, const rdb::descFld type) {
  const auto word = nextWord();
  if (!word) {
    refuse(ctx, std::format("{}: missing {} value", command, rdb::GetStringdescFld(type)));
    return std::nullopt;
  }
  auto value = parseValue(type, *word, ctx.dacc->getPayload()->isHex() ? kHexBase : kDecimalBase);
  if (!value) refuse(ctx, std::format("{}: '{}' is not a valid {} value", command, *word, rdb::GetStringdescFld(type)));
  return value;
}

}  // namespace cmdArgs
