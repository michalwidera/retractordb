#include "formatters.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <format>
#include <iostream>
#include <numeric>
#include <optional>
#include <print>
#include <sstream>
#include <utility>

using boost::property_tree::ptree;

const std::vector<std::string> Formatter::colors_ = {"red",   "blue", "green",  "orange", "purple",
                                                     "brown", "pink", "yellow", "cyan",   "magenta"};

bool Formatter::isNullAt(const std::string &nullmap, int index) {
  return index >= 0 && std::cmp_less(index, nullmap.size()) && nullmap[static_cast<std::size_t>(index)] == '1';
}

bool Formatter::isAllNull(const std::string &nullmap, int count) {
  if (count <= 0) return false;
  for (int i = 0; i < count; i++) {
    if (!isNullAt(nullmap, i)) return false;
  }
  return true;
}

std::string Formatter::displayedValue(const ptree &row, int index, const std::string &nullmap, formatMode mode) {
  if (!isNullAt(nullmap, index)) return row.get(std::to_string(index), "");
  return mode == formatMode::GNUPLOT ? "NaN" : "null";
}

std::vector<Formatter::Column> Formatter::columns(const ptree &schema) {
  std::vector<Column> ret;
  const auto fields = schema.get_child_optional("db.field");
  if (!fields) return ret;
  for (const auto &v : *fields) {
    const auto name = v.second.get_value<std::string>();
    const int width = std::max(1, schema.get<int>("db.field_count." + name, 1));
    for (int index = 0; index < width; ++index)
      ret.push_back({name, index, width});
  }
  return ret;
}

void Formatter::initGnuplot(std::tuple<int, int, int> dim, bool rightToLeft) {
  std::println("set term qt noraise");
  std::println("set style fill transparent solid 0.5");
  if (rightToLeft)
    std::println("set xrange [{}:0]", std::get<0>(dim));
  else
    std::println("set xrange [0:{}]", std::get<0>(dim));
  std::println("set yrange [{}:{}]", std::get<1>(dim), std::get<2>(dim));
  std::println("set ticslevel 0");
  std::println("set hidden3d");
  std::println("set view 60,30");
}

void Formatter::renderRaw(const ptree &row, int count, const std::string &nullmap, bool skipNull) {
  if (skipNull && isAllNull(nullmap, count)) return;
  for (int i = 0; i < count; i++)
    std::print("{} ", displayedValue(row, i, nullmap, formatMode::RAW));
  std::print("\r\n");
}

void Formatter::renderGnuplot(const ptree &row, int count, const std::string &nullmap, const std::string &input,
                              const ptree &schema, std::tuple<int, int, int> dim) {
  pushGnuplot(row, count, nullmap, dim);
  emitGnuplot(schema);
}

void Formatter::pushGnuplot(const ptree &row, int count, const std::string &nullmap, std::tuple<int, int, int> dim) {
  if (std::cmp_less(gnuplot_lines_.size(), count)) gnuplot_lines_.resize(static_cast<std::size_t>(count));

  const auto window = static_cast<size_t>(std::get<0>(dim));

  for (int i = 0; i < count; i++) {
    gnuplot_lines_[i].push_front(displayedValue(row, i, nullmap, formatMode::GNUPLOT));
    if (gnuplot_lines_[i].size() > window) gnuplot_lines_[i].pop_back();
  }
}

void Formatter::emitGnuplot(const ptree &schema) const {
  const auto count = static_cast<int>(gnuplot_lines_.size());
  // Liczba krzywych w poleceniu `plot` MUSI rownac sie liczbie blokow danych ponizej --
  // gnuplot czyta dokladnie jeden blok na kazde '-'. Wiersz niesie jedna wartosc na ELEMENT,
  // wiec lista pol schematu przestala go opisywac: dla INTEGER[3] szly trzy bloki przy jednej
  // zadeklarowanej krzywej i gnuplot dlawil sie reszta. Tytuly biora sie teraz ze
  // splaszczonych kolumn, a gdy schemat jest od wiersza krotszy (starszy serwer, bez
  // db.field_count), brakujace dostaja nazwe zastepcza -- polecenie ma zostac poprawne.
  const auto schemaColumns = columns(schema);
  std::print("plot");
  for (int i = 0; i < count; i++) {
    if (i != 0) std::print(",");
    std::string columnName = "col" + std::to_string(i);
    if (std::cmp_less(i, schemaColumns.size())) {
      const auto &column = schemaColumns[static_cast<std::size_t>(i)];
      columnName         = column.width > 1 ? column.field + "[" + std::to_string(column.index) + "]" : column.field;
    }
    std::ranges::replace(columnName, '_', '-');
    std::print(" '-' u 1:2 t '[{}]' w lines lc rgb '{}'", columnName, colors_[static_cast<std::size_t>(i) % colors_.size()]);
  }
  std::print("\r\n");

  for (int i = 0; i < count; i++) {
    for (size_t j = 0; j < gnuplot_lines_[i].size(); j++)
      std::print("{} {}\r\n", j, gnuplot_lines_[i][j]);
    std::print("e\r\n");
  }
}

void Formatter::renderGnuplotOhlc(const ptree &row, int count, const std::string &nullmap, const std::string &input,
                                  std::tuple<int, int, int> dim) {
  constexpr int kOhlc = 4;  // open, high, low, close
  if (count <= kOhlc) {
    // Raz, a nie w kazdym wierszu: stdout idzie do gnuplota, wiec bez tego zdania okno
    // zostaloby puste bez slowa wyjasnienia.
    if (!ohlcShapeReported_)
      std::println(std::cerr, "xqry: --gnuplot-ohlc needs open, high, low, close and at least one sample; stream '{}' sends {}",
                   input, count);
    ohlcShapeReported_ = true;
    return;
  }
  const int samples = count - kOhlc;

  // Szerokosc okna -p liczy sie w PROBKACH, tak jak w renderGnuplot(); wiersz niesie ich
  // `samples`, wiec w oknie miesci sie tyle swiec.
  const auto window = static_cast<size_t>(std::max(1, std::get<0>(dim) / samples));
  if (std::cmp_less(gnuplot_lines_.size(), count)) gnuplot_lines_.resize(static_cast<std::size_t>(count));
  for (int i = 0; i < count; i++) {
    gnuplot_lines_[i].push_front(displayedValue(row, i, nullmap, formatMode::GNUPLOT));
    if (gnuplot_lines_[i].size() > window) gnuplot_lines_[i].pop_back();
  }

  // Najnowsza probka stoi w x = 0, jak w renderGnuplot(), wiec --gnuplot-rtl dziala bez zmian.
  // Wiersz k (0 = najnowszy) zajmuje x z [k*samples, (k+1)*samples), a swieca stoi nad srodkiem
  // tego przedzialu. Kolor liczy gnuplot: close >= open to swieca wzrostowa.
  const auto n           = static_cast<size_t>(samples);
  const auto rows        = gnuplot_lines_[0].size();
  const auto validCandle = [this](size_t k) {
    for (int i = 0; i < 4; ++i)
      if (gnuplot_lines_[i][k] == "NaN") return false;
    return true;
  };
  bool hasCandle = false;
  bool hasSample = false;
  for (size_t k = 0; k < rows; ++k) {
    hasCandle |= validCandle(k);
    for (size_t x = 0; x < n; ++x)
      if (gnuplot_lines_[kOhlc + x][k] != "NaN") hasSample = true;
  }
  if (!hasCandle && !hasSample) return;

  std::string title = input;
  std::ranges::replace(title, '_', '-');
  std::print("plot");
  if (hasCandle) std::print(" '-' u 1:2:3:4:5:6:($5>=$2?0x00a000:0xd00000) t '[{}-ohlc]' w candlesticks lc rgb variable", title);
  if (hasSample) std::print("{} '-' u 1:2 t '[{}]' w lines lc rgb 'blue'", hasCandle ? "," : "", title);
  std::print("\r\n");

  constexpr double bodyFraction = 0.8;  // czesc przedzialu wiersza zajeta przez korpus swiecy
  if (hasCandle) {
    for (size_t k = 0; k < rows; k++) {
      if (!validCandle(k)) continue;
      const auto first = static_cast<double>(k * n);
      std::print("{} {} {} {} {} {}\r\n", std::midpoint(first, first + static_cast<double>(n - 1)), gnuplot_lines_[0][k],
                 gnuplot_lines_[2][k], gnuplot_lines_[1][k], gnuplot_lines_[3][k], static_cast<double>(n) * bodyFraction);
    }
    std::print("e\r\n");
  }
  // Probki w porzadku rosnacego x - `w lines` laczy punkty w kolejnosci danych.
  if (hasSample) {
    for (size_t k = 0; k < rows; k++)
      for (size_t x = 0; x < n; x++)
        std::print("{} {}\r\n", (k * n) + x, gnuplot_lines_[kOhlc + n - 1 - x][k]);
    std::print("e\r\n");
  }
}

namespace {

/// Napis w line protocol: w cudzyslowie, z ucieczka `"` i `\`. Nowa linia konczylaby wiersz, wiec idzie
/// jako dwa znaki `\n`.
std::string influxString(const std::string &text) {
  std::string quoted = "\"";
  for (const char c : text) {
    if (c == '\n') {
      quoted += "\\n";
      continue;
    }
    if (c == '"' || c == '\\') quoted += '\\';
    quoted += c;
  }
  return quoted + '"';
}

/// Cala tresc `text` jako liczba dziesietna; strtod sam przyjmuje takze zapis szesnastkowy i spacje z przodu.
std::optional<double> decimalNumber(const std::string &text) {
  if (text.empty() || text.find_first_not_of("+-.0123456789eE") != std::string::npos) return std::nullopt;
  char *end          = nullptr;
  const double value = std::strtod(text.c_str(), &end);
  if (*end != '\0') return std::nullopt;
  return value;
}

/// Liczba dla line protocol i Graphite albo nullopt, gdy format nie ma dla niej zapisu: NaN, nieskonczonosc, tekst.
/// RATIONAL przychodzi jako `n/d` i jest dzielony tutaj, bo na ulamku baza nie policzy sredniej (#707).
std::optional<std::string> finiteNumber(const std::string &text) {
  const auto slash     = text.find('/');
  const auto numerator = decimalNumber(text.substr(0, slash));
  if (!numerator) return std::nullopt;
  if (slash == std::string::npos) return std::isfinite(*numerator) ? std::optional(text) : std::nullopt;
  const auto denominator = decimalNumber(text.substr(slash + 1));
  if (!denominator || !std::isfinite(*numerator / *denominator)) return std::nullopt;
  return std::format("{}", *numerator / *denominator);
}

}  // namespace

void Formatter::renderGraphite(const ptree &row, const std::string &nullmap, const std::string &input, const ptree &schema) {
  int i{0};
  for (const auto &column : columns(schema)) {
    // Odbiorca czyta wartosc jako liczbe i odrzuca kazdy inny wiersz.
    const auto value = finiteNumber(row.get(std::to_string(i), ""));
    if (!isNullAt(nullmap, i) && value) {
      // Element tablicy dostaje wlasny czlon sciezki: w graphite kropka JEST separatorem
      // hierarchii, wiec numbers.v.0 jest tam naturalna nazwa metryki. Pole jednoelementowe
      // zostaje bez sufiksu -- inaczej kazdy istniejacy strumien skalarny zmienilby nazwy
      // metryk, a nie o to w tej poprawce chodzi.
      const std::string metric = column.width > 1 ? column.field + "." + std::to_string(column.index) : column.field;
      std::println("{}.{} {} {}", input, metric, *value, (unsigned long long)time(nullptr));
    }
    ++i;
  }
}

void Formatter::renderInfluxDB(const ptree &row, const std::string &nullmap, const std::string &input, const ptree &schema) {
  // https://docs.influxdata.com/influxdb/v1/write_protocols/line_protocol_reference/
  using namespace std::chrono;
  int i{0};
  bool firstValNoComma(true);
  std::stringstream line;
  line << input << " ";
  for (const auto &column : columns(schema)) {
    // Bez db.field_type (starszy serwer) wartosc liczy sie jak liczba.
    const auto text  = row.get(std::to_string(i), "");
    const auto value = schema.get("db.field_type." + column.field, "") == "STRING" ? influxString(text) : finiteNumber(text);
    if (!isNullAt(nullmap, i) && value) {
      if (firstValNoComma)
        firstValNoComma = false;
      else
        line << ",";
      // Podkreslenie, nie kropka i nie nawias: w line protocol kropka rozdziela pomiar od
      // klucza pola, a nawiasy w kluczu wymagaja escapowania. v_0 przechodzi bez obrobki.
      const std::string key = column.width > 1 ? column.field + "_" + std::to_string(column.index) : column.field;
      line << key << "=" << *value;
    }
    ++i;
  }
  if (!firstValNoComma) {
    line << " " << duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
    std::println("{}", line.str());
  }
}
