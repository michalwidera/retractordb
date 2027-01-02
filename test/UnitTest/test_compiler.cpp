#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <list>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <variant>
#include <vector>

#include <gtest/gtest.h>
#include <spdlog/spdlog.h>
#include <boost/rational.hpp>
#include <boost/system/error_code.hpp>

#include "rdb/embed/engine.hpp"
#include "rdb/sizeLimits.hpp"
#include "rdbResult.hpp"
#include "retractor/lib/appConfig.hpp"
#include "retractor/lib/compiler.hpp"
#include "retractor/lib/exprSimplify.hpp"
#include "retractor/lib/planSource.hpp"
#include "retractor/lib/qTree.hpp"
#include "retractor/lib/RQLParser.hpp"

// ctest -R '^ut-test_compiler' -V

qTree coreInstance;

bool compiled = false;

bool check_compile_function() {
  // assure compile only once
  std::ifstream infl("ut_compiler.rql");
  for (std::string line; std::getline(infl, line);) {
    SPDLOG_INFO("{}", line);
  }

  if (!compiled) {
    coreInstance.clear();
    compiled = parserRQLFile_4Test(coreInstance, "ut_compiler.rql") == "OK";
  }
  return compiled;
}

// ut_compiler.rql:
// DECLARE a INTEGER, b BYTE STREAM core0, 1 FILE '/dev/urandom'
// DECLARE c INTEGER,d BYTE STREAM core1, 0.5 FILE '/dev/urandom'
// SELECT core0[0],core0[1] STREAM str1 FROM core0#core1
// SELECT * STREAM test1 FROM core@(1,-10)
// SELECT * STREAM test2 FROM core@(1,10)

TEST(xparser, check_compile) {
  // covers: query.query.1~1
  // covers: compiler.compiler.1~1
  EXPECT_TRUE(check_compile_function());
}

TEST(xparser, check_compile_result) {
  EXPECT_TRUE(check_compile_function());

  SPDLOG_INFO("coreInstance.size() {}", coreInstance.size());

  for (auto q : coreInstance) {
    SPDLOG_INFO("coreInstance[] {}, {}", q.id, q.filename);
    if (q.id == "test1") {
      EXPECT_TRUE(q.isDeclaration() == false);
    }
  }
}

TEST(xparser, check_parserRQLString) {
  auto [result, first_keyword, stream_name] =
      parserRQLString(coreInstance, "DECLARE a INTEGER, b BYTE STREAM core0, 1 FILE '/dev/urandom'");
  EXPECT_TRUE(result == "OK");
  EXPECT_TRUE(first_keyword == "DECLARE");
  EXPECT_TRUE(stream_name == "core0");
}

TEST(xparser, check_topological_sort) { qTree myInstance; }

TEST(xcompiler, refuses_non_positive_intervals_before_hash_arithmetic) {
  // Parser takich delt nie wpuszcza. Mutacja sprawdza sama granice kompilatora, takze przy
  // przeciwnych deltach, ktore bez kontroli zeruja mianownik wzoru przeplotu.
  for (const int interval : {0, -1}) {
    for (const char *name : {"a", "b", "derived"}) {
      if (interval == 0 && std::string(name) == "derived") continue;  // SELECT 0 jest jeszcze nierozwiazany.
      SCOPED_TRACE(std::format("{}: {}", name, interval));
      qTree plan;
      ASSERT_EQ(parsePlanText(plan,
                              "DECLARE av INTEGER STREAM a, 1 TEXTFILE 'a.txt'\n"
                              "DECLARE bv INTEGER STREAM b, 1 TEXTFILE 'b.txt'\n"
                              "SELECT * STREAM derived FROM a\n"
                              "SELECT * STREAM dst FROM derived#b\n")
                    .status,
                "OK");
      plan.getQuery(name).rInterval = interval;
      const auto status             = compiler(plan).compile();
      EXPECT_EQ(status, std::format("Stream '{}' has a non-positive interval; stream intervals must be > 0", name));
      EXPECT_FALSE(isInternalCompilerError(status)) << status;
    }
  }
}

TEST(xcompiler, refuses_non_positive_operator_intervals_without_parser) {
  // covers: compiler.compiler.3~1
  for (const char op : {'&', '%', '-'}) {
    for (const int interval : {0, -1}) {
      SCOPED_TRACE(std::format("{}: {}", op, interval));
      qTree plan;
      ASSERT_EQ(parsePlanText(plan, std::format("DECLARE av INTEGER STREAM a, 1/2 TEXTFILE 'a.txt'\n"
                                                "SELECT * STREAM dst FROM a{}1\n",
                                                op))
                    .status,
                "OK");
      auto &program = plan.getQuery("dst").lProgram;
      if (op == '-')
        program.back() = token(STREAM_SUBTRACT, boost::rational<int>(interval));
      else
        *std::next(program.begin()) = token(PUSH_VAL, boost::rational<int>(interval));
      const auto status = compiler(plan).compile();
      EXPECT_NE(status.find(std::format("'{}' argument must be > 0", op)), std::string::npos) << status;
      EXPECT_FALSE(isInternalCompilerError(status)) << status;
    }
  }
}

TEST(xcompiler, positive_intervals_and_zero_interval_directives_survive_recompilation) {
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "STORAGE 'temp'\n"
                          "SUBSTRAT 'memory'\n"
                          "DECLARE av INTEGER STREAM a, 1/2 TEXTFILE 'a.txt'\n"
                          "DECLARE bv INTEGER STREAM b, 1 TEXTFILE 'b.txt'\n"
                          "SELECT * STREAM joined FROM a#b\n"
                          "SELECT * STREAM slowed FROM joined-1\n")
                .status,
            "OK");
  for (int iteration = 0; iteration < 2; ++iteration) {
    ASSERT_EQ(compiler(plan).compile(), "OK");
    for (const auto &q : plan) {
      if (q.isCompilerDirective())
        EXPECT_EQ(q.rInterval, 0) << q.id;
      else
        EXPECT_GT(q.rInterval, 0) << q.id;
    }
  }
}

TEST(xcompiler, refuses_deinterleave_with_equal_intervals) {
  // Mianownik rozplotu znika dla rownych interwalow. To blad planu, takze gdy interwal
  // producenta dopiero wylicza kompilator; Boost nie moze tu wywolac fatal() hosta.
  for (const char op : {'&', '%'}) {
    for (const char *source : {"src", "(src-1/2)"}) {
      SCOPED_TRACE(std::format("{}{}1/2", source, op));
      qTree instance;
      const auto loaded = parsePlanText(instance, std::format("DECLARE a INTEGER STREAM src, 1/2 TEXTFILE 'input.txt'\n"
                                                              "SELECT * STREAM dst FROM {}{}1/2\n",
                                                              source, op));
      ASSERT_EQ(loaded.status, "OK");
      const auto status = compiler(instance).compile();
      EXPECT_NE(status.find("equal to the source interval"), std::string::npos) << status;
      EXPECT_FALSE(isInternalCompilerError(status)) << status;
    }

    qTree valid;
    ASSERT_EQ(parsePlanText(valid, std::format("DECLARE a INTEGER STREAM src, 1/2 TEXTFILE 'input.txt'\n"
                                               "SELECT * STREAM dst FROM src{}1\n",
                                               op))
                  .status,
              "OK");
    ASSERT_EQ(compiler(valid).compile(), "OK");
    EXPECT_EQ(valid.getQuery("dst").rInterval, boost::rational<int>(1));
  }
}

TEST(xcompiler, refuses_deinterleave_with_shorter_argument) {
  // Argument '&' i '%' to interwal drugiej skladowej przeplotu, a przeplot jest szybszy od obu
  // skladowych, wiec argument krotszy od interwalu zrodla nie opisuje zadnego przeplotu. Przy 3/4
  // nad zrodlem 1 kompilator dawal dotad wynik o interwale 3, ktory czytal rekordy zrodla przed ich
  // powstaniem; przy 1/4 odmawial komunikatem o "szybszym" wyniku.
  for (const char op : {'&', '%'}) {
    for (const char *source : {"src", "(src-1)"})
      for (const char *argument : {"3/4", "1/4"}) {
        SCOPED_TRACE(std::format("{}{}{}", source, op, argument));
        qTree instance;
        const auto loaded = parsePlanText(instance, std::format("DECLARE a INTEGER STREAM src, 1 TEXTFILE 'input.txt'\n"
                                                                "SELECT * STREAM dst FROM {}{}{}\n",
                                                                source, op, argument));
        ASSERT_EQ(loaded.status, "OK");
        const auto status = compiler(instance).compile();
        EXPECT_NE(status.find("shorter than the source interval"), std::string::npos) << status;
        EXPECT_FALSE(isInternalCompilerError(status)) << status;
      }

    qTree valid;
    ASSERT_EQ(parsePlanText(valid, std::format("DECLARE a INTEGER STREAM src, 1 TEXTFILE 'input.txt'\n"
                                               "SELECT * STREAM dst FROM src{}5/4\n",
                                               op))
                  .status,
              "OK");
    ASSERT_EQ(compiler(valid).compile(), "OK");
    EXPECT_EQ(valid.getQuery("dst").rInterval, boost::rational<int>(5));
  }
}

TEST(xparser, check_multiline_backslash) {
  qTree instance;
  auto result = parserRQLFile_4Test(instance, "ut_multiline.rql");
  EXPECT_EQ(result, "OK");
  EXPECT_TRUE(instance.exists("core0"));
  EXPECT_TRUE(instance.exists("str1"));
}

// --- reguly: odmowa zamiast abort(), bo ten sam parser obsluguje kanal ad-hoc -----------

TEST(xparser, rule_on_missing_stream_is_refused_not_ignored) {
  // Do 2026-09-05 petla szukajaca celu po prostu nic nie znajdowala i regula znikala bez sladu:
  // w pliku planu byla to cicho martwa regula, w ad-hoc - odpowiedz "OK" na polecenie, ktore
  // nie zrobilo nic.
  qTree instance;
  testing::internal::CaptureStderr();
  auto [result, keyword, streamName] = parserRQLString(instance, R"(
        DECLARE a INTEGER STREAM core0, 1 FILE 'a.txt'
        SELECT core0[0] STREAM dst FROM core0
        RULE r ON nosuch WHEN nosuch[0] > 0 DO DUMP -1 TO 1
      )");
  testing::internal::GetCapturedStderr();
  EXPECT_NE(result, "OK");
  EXPECT_NE(result.find("no such stream is defined"), std::string::npos) << result;
}

TEST(xparser, rule_on_declaration_is_refused_without_killing_the_process) {
  qTree instance;
  testing::internal::CaptureStderr();
  auto [result, keyword, streamName] = parserRQLString(instance, R"(
        DECLARE a INTEGER STREAM core0, 1 FILE 'a.txt'
        RULE r ON core0 WHEN core0[0] > 0 DO DUMP -1 TO 1
      )");
  testing::internal::GetCapturedStderr();
  EXPECT_NE(result, "OK");
  EXPECT_NE(result.find("declaration stream"), std::string::npos) << result;
}

TEST(xparser, duplicate_rule_name_on_one_stream_is_refused) {
  // Nazwa reguly wchodzi do nazwy pliku zrzutu (dumpManager::createDumpFile), wiec powtorka
  // znaczy dwa zadania piszace do jednego pliku.
  qTree instance;
  testing::internal::CaptureStderr();
  auto [result, keyword, streamName] = parserRQLString(instance, R"(
        DECLARE a INTEGER STREAM core0, 1 FILE 'a.txt'
        SELECT core0[0] STREAM dst FROM core0
        RULE r ON dst WHEN dst[0] > 0 DO DUMP -1 TO 1
        RULE r ON dst WHEN dst[0] > 1 DO DUMP -2 TO 2
      )");
  testing::internal::GetCapturedStderr();
  EXPECT_NE(result, "OK");
  EXPECT_NE(result.find("already defined"), std::string::npos) << result;
}

// #380: plik zrzutu to <strumien>_<regula>_dump*.tmp, wiec rozne pary o rownym rdzeniu kasowalyby
// sobie nawzajem pliki. Rdzen porownujemy bez wielkosci liter - na macOS Ab_r i ab_R to jeden plik.
TEST(xparser, dump_rules_sharing_a_dump_file_are_refused) {
  for (const char *rules :
       {"RULE b_c ON a WHEN a[0] > 0 DO DUMP -1 TO 1\nRULE c ON a_b WHEN a_b[0] > 0 DO DUMP 0 TO 2 RETENTION 3",
        "RULE R ON Ab WHEN Ab[0] > 0 DO DUMP 0 TO 1\nRULE r ON ab WHEN ab[0] > 0 DO DUMP 0 TO 1",
        "RULE r ON ab WHEN ab[0] > 0 DO DUMP 0 TO 1\nRULE R ON ab WHEN ab[0] > 1 DO DUMP 0 TO 1"}) {
    qTree instance;
    testing::internal::CaptureStderr();
    auto [result, keyword, streamName] = parserRQLString(instance, std::string(R"(
        DECLARE x INTEGER STREAM core0, 1 BINFILE 'a.dat'
        SELECT core0[0] STREAM a FROM core0
        SELECT core0[0] STREAM a_b FROM core0
        SELECT core0[0] STREAM Ab FROM core0
        SELECT core0[0] STREAM ab FROM core0
      )") + rules);
    testing::internal::GetCapturedStderr();
    EXPECT_NE(result, "OK") << rules;
    EXPECT_NE(result.find("would write the same dump file"), std::string::npos) << result;
  }
}

// Rozne rdzenie nie sa kolizja: a/bc i ab/c to pliki a_bc i ab_c. Instancje rodziny generatora
// nazywaja sie gen$k, wiec ich pliki (gen$k_b_c) nie zderzaja sie z gen_b_c strumienia gen_b.
// DO SYSTEM nie pisze pliku, wiec jego rdzen (a_b_c) nie zajmuje nazwy zrzutu c na a_b.
TEST(xparser, dump_rules_with_distinct_dump_files_are_accepted) {
  qTree instance;
  auto [result, keyword, streamName] = parserRQLString(instance, R"(
        DECLARE x INTEGER STREAM core0, 1 BINFILE 'a.dat'
        SELECT core0[0] STREAM a FROM core0
        SELECT core0[0] STREAM ab FROM core0
        SELECT core0[0] STREAM a_b FROM core0
        SELECT core0[$] STREAM gen[2] FROM core0
        SELECT core0[0] STREAM gen_b FROM core0
        RULE bc ON a WHEN a[0] > 0 DO DUMP 0 TO 1 RETENTION 3
        RULE c ON ab WHEN ab[0] > 0 DO DUMP 0 TO 1 RETENTION 2
        RULE b_c ON gen WHEN gen[0] > 0 DO DUMP 0 TO 1
        RULE c ON gen_b WHEN gen_b[0] > 0 DO DUMP 0 TO 1
        RULE b_c ON a WHEN a[0] > 1 DO SYSTEM 'true'
        RULE c ON a_b WHEN a_b[0] > 0 DO DUMP 0 TO 1
      )");
  EXPECT_EQ(result, "OK");
}

TEST(xparser, empty_dump_range_is_refused_by_the_parser) {
  // Rownosc granic nie opisuje zadnego zrzutu, a nizej czekal na nia FatalError w
  // compiler::computeRequiredCapacities() - czyli w kanale ad-hoc smierc serwera.
  qTree instance;
  testing::internal::CaptureStderr();
  auto [result, keyword, streamName] = parserRQLString(instance, R"(
        DECLARE a INTEGER STREAM core0, 1 FILE 'a.txt'
        SELECT core0[0] STREAM dst FROM core0
        RULE r ON dst WHEN dst[0] > 0 DO DUMP 5 TO 5
      )");
  testing::internal::GetCapturedStderr();
  EXPECT_NE(result, "OK");
  EXPECT_NE(result.find("is empty"), std::string::npos) << result;
}

TEST(xparser, dump_range_signs_are_read_from_the_neighbouring_child) {
  // Znak jest opcjonalnym dzieckiem reguly `dumppart`, wiec pozycje dzieci przesuwaja sie wraz
  // z jego obecnoscia. Odczyt ze stalej pozycji children[4] wychodzil dla zakresu BEZ znakow
  // poza wektor - w Debug asercja biblioteki standardowej, w Release odczyt spoza zakresu.
  struct Case {
    std::string range;
    long int left;
    long int right;
  };
  for (const auto &testCase : {Case{"5 TO 8", 5, 8}, Case{"-5 TO 8", -5, 8}, Case{"-5 TO -1", -5, -1}}) {
    qTree instance;
    auto [result, keyword, streamName] = parserRQLString(instance, R"(
        DECLARE a INTEGER STREAM core0, 1 FILE 'a.txt'
        SELECT core0[0] STREAM dst FROM core0
        RULE r ON dst WHEN dst[0] > 0 DO DUMP )" + testCase.range + "\n");
    ASSERT_EQ(result, "OK") << testCase.range;
    const auto &attached = instance.getQuery("dst").lRules;
    ASSERT_EQ(attached.size(), 1U) << testCase.range;
    EXPECT_EQ(attached.front().dumpRange.first, testCase.left) << testCase.range;
    EXPECT_EQ(attached.front().dumpRange.second, testCase.right) << testCase.range;
  }
}

// --- literal spoza zakresu typu: blad planu, nie std::terminate (#306) --------------------

// Metody exit* listenera biegna z noexcept-owego destruktora antlrcpp::FinalAction, wiec
// std::out_of_range z std::stoi konczyl proces - w kanale ad-hoc proces SERWERA. Po jednym
// przypadku na kazde miejsce konwersji w RQLParser.cpp. Tabela jest parametryzowana, a nie
// petla, bo przed poprawka pierwszy przypadek zabijal cala binarke: kazdy z nich musi dac sie
// uruchomic osobno (--gtest_filter='*out_of_range*/<nazwa>').
struct OutOfRangeLiteral {
  std::string name;       // nazwa przypadku w --gtest_filter
  std::string statement;  // instrukcja dopisana do planu tla
  std::string literal;    // tekst literalu, ktory ma wrocic w komunikacie
};

// Bez tej funkcji gtest drukuje parametr jako surowe bajty obiektu, razem z niezainicjowana
// czescia buforow std::string - ut_compiler-valgrind zglasza to jako blad.
void PrintTo(const OutOfRangeLiteral &testCase, std::ostream *os) { *os << testCase.name; }

class xparser_out_of_range : public testing::TestWithParam<OutOfRangeLiteral> {};

TEST_P(xparser_out_of_range, literal_is_a_plan_error) {
  qTree instance;
  testing::internal::CaptureStderr();
  auto [result, keyword, streamName] = parserRQLString(instance, R"(
        DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'
        SELECT src[0] STREAM dst FROM src
      )" + GetParam().statement + "\n");
  const std::string diagnostics      = testing::internal::GetCapturedStderr();
  EXPECT_NE(result.find("numeric literal " + GetParam().literal + " is out of range"), std::string::npos) << result;
  // Literal spoza zakresu nie jest przy okazji zerowym interwalem (#308): wartosc zastepcza
  // nie moze dolozyc drugiego komunikatu.
  EXPECT_FALSE(diagnostics.contains("greater than zero")) << diagnostics;
}

const std::string kHugeInt   = "99999999999";
const std::string kHugeFloat = "1" + std::string(40, '0') + ".0";  // ponad FLT_MAX: std::stof
const std::string kHugeReal  = std::string(400, '9') + ".0";       // ponad DBL_MAX: std::stod

INSTANTIATE_TEST_SUITE_P(
    xparser, xparser_out_of_range,
    testing::Values(
        OutOfRangeLiteral{"declare_decimal", "DECLARE b INTEGER STREAM big, " + kHugeInt + " FILE 'b.txt'", kHugeInt},
        OutOfRangeLiteral{"declare_fraction_nom", "DECLARE b INTEGER STREAM big, " + kHugeInt + "/1 FILE 'b.txt'", kHugeInt},
        OutOfRangeLiteral{"declare_fraction_den", "DECLARE b INTEGER STREAM big, 1/" + kHugeInt + " FILE 'b.txt'", kHugeInt},
        OutOfRangeLiteral{"declare_float", "DECLARE b INTEGER STREAM big, " + kHugeReal + " FILE 'b.txt'", kHugeReal},
        // W zakresie double, ale nie rational<int>: Rationalize() oddawal 0/1 bez slowa.
        OutOfRangeLiteral{"declare_float_above_rational", "DECLARE b INTEGER STREAM big, 3000000000.0 FILE 'b.txt'",
                          "3000000000.0"},
        OutOfRangeLiteral{"declare_float_below_rational", "DECLARE b INTEGER STREAM big, 0.00000001 FILE 'b.txt'", "0.00000001"},
        OutOfRangeLiteral{"field_array_size", "DECLARE b INTEGER[" + kHugeInt + "] STREAM big, 1 FILE 'b.txt'", kHugeInt},
        OutOfRangeLiteral{"expression_decimal", "SELECT src[0]+" + kHugeInt + " STREAM big FROM src", kHugeInt},
        OutOfRangeLiteral{"expression_float", "SELECT src[0]+" + kHugeFloat + " STREAM big FROM src", kHugeFloat},
        OutOfRangeLiteral{"time_move", "SELECT src[0] STREAM big FROM src>" + kHugeInt, kHugeInt},
        OutOfRangeLiteral{"agse_step", "SELECT * STREAM big FROM src@(" + kHugeInt + ",1)", kHugeInt},
        OutOfRangeLiteral{"agse_window", "SELECT * STREAM big FROM src@(1," + kHugeInt + ")", kHugeInt},
        OutOfRangeLiteral{"agse_negative_window", "SELECT * STREAM big FROM src@(1,-" + kHugeInt + ")", kHugeInt},
        OutOfRangeLiteral{"record_window_width", "SELECT MIN(src[0]:" + kHugeInt + ") STREAM big FROM src", kHugeInt},
        OutOfRangeLiteral{"retention_capacity", "SELECT src[0] STREAM big FROM src RETENTION " + kHugeInt, kHugeInt},
        OutOfRangeLiteral{"retention_segments", "SELECT src[0] STREAM big FROM src RETENTION 10 " + kHugeInt, kHugeInt},
        OutOfRangeLiteral{"generator_size", "SELECT src[0] STREAM cells[" + kHugeInt + "] FROM src", kHugeInt},
        // Indeks pola kompilator czytal przez atoi: 2^32 dawalo po cichu `src[0]`, a 2^32-1 - indeks -1,
        // ktory ad-hoc przechodzil z "OK" i konczyl serwer przy pierwszym rekordzie (A2 M10).
        OutOfRangeLiteral{"field_index_wraps_to_zero", "SELECT src[4294967296] STREAM big FROM src", "4294967296"},
        OutOfRangeLiteral{"field_index_wraps_to_minus_one", "SELECT src[4294967295] STREAM big FROM src", "4294967295"},
        OutOfRangeLiteral{"to_string_width", "SELECT to_string(src[0]:" + kHugeInt + ") STREAM big FROM src", kHugeInt},
        OutOfRangeLiteral{"dump_left", "RULE r ON dst WHEN dst[0] > 0 DO DUMP -" + kHugeInt + " TO 1", kHugeInt},
        OutOfRangeLiteral{"dump_right", "RULE r ON dst WHEN dst[0] > 0 DO DUMP -1 TO " + kHugeInt, kHugeInt},
        OutOfRangeLiteral{"dump_retention", "RULE r ON dst WHEN dst[0] > 0 DO DUMP -1 TO 1 RETENTION " + kHugeInt, kHugeInt}),
    [](const testing::TestParamInfo<OutOfRangeLiteral> &info) { return info.param.name; });

TEST(xparser, literals_at_the_edge_of_their_type_are_still_accepted) {
  // Kontrola w druga strone: odmowa ma dotyczyc wylacznie literalu SPOZA zakresu. Gorna granica
  // `int` w wyrazeniu oraz obie granice, w ktorych Rationalize() oddaje interwal dokladnie.
  for (const std::string statement :
       {"SELECT src[0]+2147483647 STREAM edge FROM src", "DECLARE b INTEGER STREAM edge, 2147483647.0 FILE 'b.txt'",
        "DECLARE b INTEGER STREAM edge, 0.000001 FILE 'b.txt'"}) {
    qTree instance;
    auto [result, keyword, streamName] = parserRQLString(instance, R"(
        DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'
      )" + statement + "\n");
    EXPECT_EQ(result, "OK") << statement;
  }
}

// --- literal w zakresie int, ale absurdalny jako wymiar: blad planu (A2 M11) ------------------

// `STREAM x[N]`, `TYP[N]`, `@(step, window)`, `>N` i reszta tych pozycji przyjmowaly kazdy int.
// Wartosc absurdalna jako rozmiar konczyla sie std::bad_alloc, OOM killerem albo przepelnieniem int
// w procesie DZIALAJACEGO serwera - kanal ad-hoc i `--reset` biegna przez ten sam parser. Po dwa
// przypadki na pozycje: granica przechodzi, granica+1 odpada komunikatem z literalem i granica.
struct DimensionLimit {
  std::string name;       // nazwa przypadku w --gtest_filter
  std::string statement;  // szablon instrukcji dopisanej do planu tla; `{}` zastepuje literal
  std::string what;       // nazwa wymiaru w komunikacie odmowy
  int limit;
};

void PrintTo(const DimensionLimit &testCase, std::ostream *os) { *os << testCase.name; }

class xparser_dimension_limit : public testing::TestWithParam<DimensionLimit> {
 protected:
  static std::string parseWithLiteral(const DimensionLimit &testCase, int literal) {
    std::string statement  = testCase.statement;
    const auto placeholder = statement.find("{}");
    statement.replace(placeholder, 2, std::to_string(literal));
    qTree instance;
    testing::internal::CaptureStderr();
    auto [result, keyword, streamName] = parserRQLString(instance, R"(
        DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'
        SELECT src[0] STREAM dst FROM src
      )" + statement + "\n");
    testing::internal::GetCapturedStderr();
    return result;
  }
};

TEST_P(xparser_dimension_limit, value_at_the_limit_is_accepted) {
  EXPECT_EQ(parseWithLiteral(GetParam(), GetParam().limit), "OK");
}

TEST_P(xparser_dimension_limit, value_above_the_limit_is_a_plan_error) {
  const auto &testCase     = GetParam();
  const std::string result = parseWithLiteral(testCase, testCase.limit + 1);
  const std::string reason =
      testCase.what + " " + std::to_string(testCase.limit + 1) + " exceeds the limit " + std::to_string(testCase.limit);
  EXPECT_TRUE(result.contains(reason)) << result;
}

INSTANTIATE_TEST_SUITE_P(
    xparser, xparser_dimension_limit,
    testing::Values(
        DimensionLimit{"generator_size", "SELECT src[$] STREAM cells[{}] FROM src", "stream generator size", 148},
        DimensionLimit{"field_array_size", "DECLARE b INTEGER[{}] STREAM big, 1 FILE 'b.txt'", "field size", 65536},
        DimensionLimit{"string_length", "DECLARE b STRING[{}] STREAM big, 1 FILE 'b.txt'", "field size", 65536},
        DimensionLimit{"to_string_width", "SELECT to_string(src[0]:{}) STREAM big FROM src", "to_string width", 65536},
        DimensionLimit{"agse_step", "SELECT * STREAM big FROM src@({},1)", "AGSE step", 65536},
        DimensionLimit{"agse_window", "SELECT * STREAM big FROM src@(1,{})", "AGSE window", 65536},
        DimensionLimit{"agse_negative_window", "SELECT * STREAM big FROM src@(1,-{})", "AGSE window", 65536},
        DimensionLimit{"time_move", "SELECT src[0] STREAM big FROM src>{}", "time shift", 65536},
        DimensionLimit{"record_window_min", "SELECT MIN(src[0]:{}) STREAM big FROM src", "record window width", 65536},
        DimensionLimit{"record_window_max", "SELECT MAX(src[0]:{}) STREAM big FROM src", "record window width", 65536},
        DimensionLimit{"record_window_avg", "SELECT AVG(src[0]:{}) STREAM big FROM src", "record window width", 65536},
        DimensionLimit{"record_window_sumc", "SELECT SUMC(src[0]:{}) STREAM big FROM src", "record window width", 65536},
        DimensionLimit{"dump_left", "RULE r ON dst WHEN dst[0] > 0 DO DUMP -{} TO 1", "DUMP range bound", 65536},
        DimensionLimit{"dump_right", "RULE r ON dst WHEN dst[0] > 0 DO DUMP -1 TO {}", "DUMP range bound", 65536},
        DimensionLimit{"dump_retention", "RULE r ON dst WHEN dst[0] > 0 DO DUMP -1 TO 1 RETENTION {}", "DUMP RETENTION", 256}),
    [](const testing::TestParamInfo<DimensionLimit> &info) { return info.param.name; });

TEST(xcompiler, rule_condition_reaching_another_stream_is_refused) {
  // covers: compiler.compiler.6~1
  // Warunek reguly ewaluator liczy na payloadzie WYJSCIOWYM celu i bierze z tokenu wylacznie
  // indeks - nazwa schematu jest ignorowana. Odwolanie do cudzego strumienia czytaloby wiec
  // pod tym indeksem wlasny rekord: cicho i zawsze zle.
  qTree instance;
  auto [parseResult, keyword, streamName] = parserRQLString(instance, R"(
        DECLARE a INTEGER STREAM core0, 1 FILE 'a.txt'
        SELECT core0[0] STREAM dst FROM core0
        RULE r ON dst WHEN core0[0] > 0 DO DUMP -1 TO 1
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  const auto result = compilerInstance.compile();
  EXPECT_NE(result, "OK");
  EXPECT_NE(result.find("only the record of the stream it is attached to"), std::string::npos) << result;
}

TEST(xcompiler, shares_commutative_add_select_computation) {
  // covers: compiler.compiler.10~1
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE ax INTEGER, ay INTEGER STREAM a, 1 FILE 'a.txt'
        DECLARE bx INTEGER, by INTEGER STREAM b, 2 FILE 'b.txt'
        SELECT a[_]*b[_] STREAM c1 FROM a+b
        SELECT a[_]*b[_] STREAM c2 FROM b+a
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");
  ASSERT_TRUE(instance.exists("c1"));
  ASSERT_TRUE(instance.exists("c2"));

#if RDB_OPT_SHARE_EQUIVALENT_SELECTS && RDB_OPT_COMMUTATIVE_ADD
  auto &c1 = instance.getQuery("c1");
  auto &c2 = instance.getQuery("c2");
  ASSERT_EQ(c1.lProgram.size(), 1);
  ASSERT_EQ(c2.lProgram.size(), 1);

  const auto sharedId = c1.lProgram.front().getStr_();
  EXPECT_EQ(c2.lProgram.front().getStr_(), sharedId);
  EXPECT_TRUE(sharedId.starts_with("STREAM_SELECT_"));
  ASSERT_TRUE(instance.exists(sharedId));
  EXPECT_TRUE(instance.getQuery(sharedId).isSubstrat);
  EXPECT_EQ(instance.getQuery(sharedId).lSchema.size(), 2);
#else
  EXPECT_EQ(instance.getQuery("c1").lProgram.size(), 3);
  EXPECT_EQ(instance.getQuery("c2").lProgram.size(), 3);
  EXPECT_EQ(std::ranges::count_if(instance, [](const query &qry) { return qry.id.starts_with("STREAM_SELECT_"); }), 0);
#endif
}

TEST(xcompiler, shares_syntactically_identical_add_select_computation) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE ax INTEGER, ay INTEGER STREAM a, 1 FILE 'a.txt'
        DECLARE bx INTEGER, by INTEGER STREAM b, 2 FILE 'b.txt'
        SELECT a[_]*b[_] STREAM c1 FROM a+b
        SELECT a[_]*b[_] STREAM c2 FROM a+b
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

#if RDB_OPT_SHARE_EQUIVALENT_SELECTS
  ASSERT_EQ(instance.getQuery("c1").lProgram.size(), 1);
  ASSERT_EQ(instance.getQuery("c2").lProgram.size(), 1);
  EXPECT_EQ(instance.getQuery("c1").lProgram.front().getStr_(), instance.getQuery("c2").lProgram.front().getStr_());
#else
  EXPECT_EQ(instance.getQuery("c1").lProgram.size(), 3);
  EXPECT_EQ(instance.getQuery("c2").lProgram.size(), 3);
  EXPECT_EQ(std::ranges::count_if(instance, [](const query &qry) { return qry.id.starts_with("STREAM_SELECT_"); }), 0);
#endif
}

namespace {
const std::string selectPairSources =
    "SUBSTRAT 'memory'\n"
    "DECLARE v INTEGER STREAM A, 1 TEXTFILE 'select_a.txt'\n"
    "DECLARE w INTEGER STREAM B, 1 TEXTFILE 'select_b.txt'\n";

// #678: identyczne deskryptory nie wykrywają podmiany wartości drugiego wyjścia.
void checkSelectPair(const std::string &queries, const std::vector<int> &input, const std::vector<int> &m1,
                     const std::vector<int> &m2, bool expectShared) {
  SCOPED_TRACE(queries);
  {
    std::ofstream a("select_a.txt"), b("select_b.txt");
    for (int value : input) {
      a << value << '\n';
      b << "0\n";
    }
  }
  auto engine = rdbtest::ok(rdb::embed::Engine::create());
  ASSERT_RDB_OK(engine->compile(selectPairSources + queries));
  const auto streams = rdbtest::ok(engine->streams());
  EXPECT_EQ(std::ranges::count_if(streams, [](const auto &id) { return id.starts_with("STREAM_SELECT_"); }),
            expectShared ? 1 : 0);

  while (rdbtest::ok(engine->step())) {}
  auto checkOutput = [&](const std::string &id, const std::vector<int> &expected) {
    ASSERT_EQ(rdbtest::ok(engine->recordCount(id)), expected.size()) << id;
    for (size_t i = 0; i < expected.size(); ++i)
      EXPECT_EQ(rdbtest::ok(engine->record(id, i)).getItemVT(0), rdb::descFldVT(expected[i])) << id << "[" << i << "]";
  };
  checkOutput("m1", m1);
  checkOutput("m2", m2);
}
}  // namespace

TEST(xcompiler, select_sharing_preserves_float_literals) {
  // covers: compiler.compiler.10~1
  const std::vector<int> input(7, 10000000), first(7, 12345610), second(7, 12345620);
  const std::string m1 = "SELECT int(A[0]*1.234561+B[0]) STREAM m1 FROM A+B\n";
  for (const auto *from : {"A+B", "B+A"}) {
    const auto m2 = std::format("SELECT int(A[0]*1.234562+B[0]) STREAM m2 FROM {}\n", from);
    checkSelectPair(m1 + m2, input, first, second, false);
    checkSelectPair(m2 + m1, input, first, second, false);
  }
#if RDB_OPT_SHARE_EQUIVALENT_SELECTS && RDB_OPT_COMMUTATIVE_ADD
  constexpr bool shared = true;
#else
  constexpr bool shared = false;
#endif
  checkSelectPair(m1 + "SELECT int(A[0]*1.234561+B[0]) STREAM m2 FROM B+A\n", input, first, first, shared);
}

TEST(xcompiler, select_sharing_preserves_divisor_type) {
  // Oba dzielniki wypisują się jako PUSH_VAL(2), ale tylko pierwszy daje dzielenie całkowite.
  checkSelectPair(
      "SELECT int((A[0]+B[0])/2+0.5) STREAM m1 FROM A+B\n"
      "SELECT int((A[0]+B[0])/2.0+0.5) STREAM m2 FROM B+A\n",
      {1, 2, 3, 4, 5}, {0, 1, 1, 2, 2}, {1, 1, 2, 2, 3}, false);
}

TEST(xcompiler, select_sharing_respects_string_boundaries) {
  // Przeniesienie fragmentu dawnego klucza między literałami zachowuje jego wydruk i szerokość pola.
  qTree plan;
  ASSERT_EQ(parsePlanText(plan, selectPairSources +
                                    "SELECT 'x)}FIELD{A:0}TOKEN{ADD(0)}TOKEN{PUSH_VAL(y'+A[0]+'z' STREAM m1 FROM A+B\n"
                                    "SELECT 'x'+A[0]+'y)}FIELD{A:0}TOKEN{ADD(0)}TOKEN{PUSH_VAL(z' STREAM m2 FROM A+B\n")
                .status,
            "OK");
  ASSERT_EQ(compiler(plan).compile(), "OK");
  EXPECT_FALSE(plan.exists("STREAM_SELECT_m1"));
}

TEST(xcompiler, select_sharing_preserves_double_precision) {
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "LET K : DOUBLE = 1.000000000000001\n"
                          "LET L : DOUBLE = 1.000000000000002\n" +
                              selectPairSources +
                              "SELECT A[0]*?K STREAM m1 FROM A+B\n"
                              "SELECT A[0]*?L STREAM m2 FROM A+B\n")
                .status,
            "OK");
  ASSERT_EQ(compiler(plan).compile(), "OK");
  EXPECT_FALSE(plan.exists("STREAM_SELECT_m1"));
}

TEST(xcompiler, select_sharing_projects_flat_slots_after_string) {
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "DECLARE v INTEGER[2] STREAM A, 1 TEXTFILE 'a.txt'\n"
                          "DECLARE w INTEGER STREAM B, 1 TEXTFILE 'b.txt'\n"
                          "SELECT to_string(B[0]:8), A[_] STREAM m1 FROM A+B\n"
                          "SELECT to_string(B[0]:8), A[_] STREAM m2 FROM A+B\n")
                .status,
            "OK");
  ASSERT_EQ(compiler(plan).compile(), "OK");
#if RDB_OPT_SHARE_EQUIVALENT_SELECTS
  for (const auto *id : {"m1", "m2"}) {
    const auto &projection = plan.getQuery(id);
    ASSERT_EQ(projection.lProgram.size(), 1U);
    ASSERT_EQ(projection.lProgram.front().getStr_(), "STREAM_SELECT_m1");
    const auto &fields = projection.lSchema;
    ASSERT_EQ(fields.size(), 3U);
    // Po localizeFieldOffsets() PUSH_ID wskazuje już bufor wejściowy projekcji.
    int slot = 0;
    for (const auto &f : fields) {
      ASSERT_EQ(f.lProgram.size(), 1U);
      EXPECT_EQ(f.lProgram.front().getCommandID(), PUSH_ID);
      EXPECT_EQ(f.lProgram.front().getVT(), rdb::descFldVT(std::make_pair(projection.id, slot++)));
    }
  }
#endif
}

TEST(xcompiler, select_sharing_distinguishes_null_from_text) {
  // Gramatyka nie ma literału NULL. Podstawiamy go w programie przed kompilacją.
  qTree plan;
  ASSERT_EQ(parsePlanText(plan, selectPairSources + "SELECT isnull(A[0]+'null') STREAM m1 FROM A+B\n"
                                                    "SELECT isnull(A[0]+'null') STREAM m2 FROM A+B\n")
                .status,
            "OK");
  auto &program = plan.getQuery("m1").lSchema.front().lProgram;
  auto literal  = std::ranges::find_if(program, [](const token &t) { return t.getCommandID() == PUSH_VAL; });
  ASSERT_NE(literal, program.end());
  *literal = token(PUSH_VAL, std::monostate{});
  ASSERT_EQ(compiler(plan).compile(), "OK");
  EXPECT_FALSE(plan.exists("STREAM_SELECT_m1"));
}

#if RDB_OPT_SHARE_EQUIVALENT_SELECTS && RDB_OPT_COMMUTATIVE_ADD
constexpr bool sharesSwappedAdd = true;
#else
constexpr bool sharesSwappedAdd = false;
#endif

// #766: nazwa strumienia wskazuje jego pierwsze wystąpienie w FROM, więc zamiana składników zmienia pole, które ona czyta.
TEST(xcompiler, select_sharing_keeps_the_occurrence_of_a_repeated_source) {
  // covers: compiler.compiler.10~1, compiler.compiler.34~1
  const std::vector<int> input{1, 2, 3, 4, 5, 6, 7, 8};
  const std::vector<int> shiftedByOne{2, 3, 4, 5, 6, 7}, shiftedByTwo{1, 2, 3, 4, 5, 6};
  const std::vector<std::pair<std::string, std::string>> swapped{
      {"(A>1)+(A>2)", "(A>2)+(A>1)"},
      {"((A>1)+B)+(A>2)", "(A>2)+((A>1)+B)"},
      {"((A>1)+B)+(A>2)", "((A>2)+B)+(A>1)"},
      {"B+((A>1)+(A>2))", "((A>2)+(A>1))+B"},
  };
  for (const auto *fields : {"A[0]", "A.v", "A[_]"})
    for (const auto &[first, second] : swapped)
      checkSelectPair(std::format("SELECT {0} STREAM m1 FROM {1}\nSELECT {0} STREAM m2 FROM {2}\n", fields, first, second),
                      input, shiftedByOne, shiftedByTwo, false);
  checkSelectPair(
      "SELECT A[0] STREAM m1 FROM ((A>1)+(A>2))>1\n"
      "SELECT A[0] STREAM m2 FROM ((A>2)+(A>1))>1\n",
      input, {2, 3, 4, 5, 6}, {1, 2, 3, 4, 5}, false);
}

// #766: `*` nad przeplotem nazywa pola według lewej składowej, więc przestawiona suma w prawej nie zmienia listy pól.
TEST(xcompiler, select_sharing_keeps_the_order_of_a_sum_under_an_interleave) {
  // covers: compiler.compiler.10~1, compiler.compiler.34~1
  const std::vector<int> input{1, 2, 3, 4};
  checkSelectPair(
      "SELECT * STREAM m1 FROM (A+B)#(A+B)\n"
      "SELECT * STREAM m2 FROM (A+B)#(B+A)\n",
      input, {1, 1, 2, 2, 3, 3, 4}, {0, 1, 0, 2, 0, 3, 0}, false);
  checkSelectPair(
      "SELECT * STREAM m1 FROM A#((A+B)@(2,1))\n"
      "SELECT * STREAM m2 FROM A#((B+A)@(2,1))\n",
      input, {1, 1, 2, 2, 3, 3, 4}, {0, 1, 0, 2, 0, 3, 0}, false);
}

TEST(xcompiler, select_sharing_survives_a_swap_that_keeps_every_field) {
  // covers: compiler.compiler.10~1, compiler.compiler.34~1
  const std::vector<int> input{1, 2, 3, 4, 5};
  // Składnik stojący wprost w FROM wskazuje zawsze siebie, także gdy ten sam strumień stoi pod drugim.
  checkSelectPair(
      "SELECT A[0] STREAM m1 FROM A+(A>1)\n"
      "SELECT A[0] STREAM m2 FROM (A>1)+A\n",
      input, {2, 3, 4, 5}, {2, 3, 4, 5}, sharesSwappedAdd);

  // Składniki o różnej szerokości, zamienione na obu poziomach.
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "DECLARE v INTEGER[3] STREAM A, 1 TEXTFILE 'a.txt'\n"
                          "DECLARE w INTEGER[2] STREAM B, 1 TEXTFILE 'b.txt'\n"
                          "DECLARE u INTEGER STREAM C, 1 TEXTFILE 'c.txt'\n"
                          "SELECT A[2]+B[1]+C[0] STREAM m1 FROM (A+B)+C\n"
                          "SELECT A[2]+B[1]+C[0] STREAM m2 FROM C+(B+A)\n")
                .status,
            "OK");
  ASSERT_EQ(compiler(plan).compile(), "OK");
  EXPECT_EQ(plan.exists("STREAM_SELECT_m1"), sharesSwappedAdd);
}

TEST(xcompiler, does_not_share_order_sensitive_selects) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE ax INTEGER, ay INTEGER STREAM a, 1 FILE 'a.txt'
        DECLARE bx INTEGER, by INTEGER STREAM b, 2 FILE 'b.txt'
        SELECT * STREAM d1 FROM a+b
        SELECT * STREAM d2 FROM b+a
        SELECT a[0],b[1] STREAM e1 FROM a+b
        SELECT b[1],a[0] STREAM e2 FROM b+a
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  const auto sharedCount =
      std::ranges::count_if(instance, [](const query &qry) { return qry.id.starts_with("STREAM_SELECT_"); });
  EXPECT_EQ(sharedCount, 0);
  EXPECT_EQ(instance.getQuery("d1").lProgram.size(), 3);
  EXPECT_EQ(instance.getQuery("d2").lProgram.size(), 3);
  EXPECT_EQ(instance.getQuery("e1").lProgram.size(), 3);
  EXPECT_EQ(instance.getQuery("e2").lProgram.size(), 3);
}

TEST(xcompiler, does_not_share_different_result_shapes) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE ax INTEGER, ay INTEGER STREAM a, 1 FILE 'a.txt'
        DECLARE bx INTEGER, by INTEGER STREAM b, 2 FILE 'b.txt'
        SELECT to_string(a[0]:8) STREAM narrow FROM a+b
        SELECT to_string(a[0]:16) STREAM wide FROM b+a
        SELECT to_float(a[0]) STREAM as_float FROM a+b
        SELECT to_double(a[0]) STREAM as_double FROM b+a
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  const auto sharedCount =
      std::ranges::count_if(instance, [](const query &qry) { return qry.id.starts_with("STREAM_SELECT_"); });
  EXPECT_EQ(sharedCount, 0);
  EXPECT_EQ(instance.getQuery("narrow").lProgram.size(), 3);
  EXPECT_EQ(instance.getQuery("wide").lProgram.size(), 3);
  EXPECT_EQ(instance.getQuery("as_float").lProgram.size(), 3);
  EXPECT_EQ(instance.getQuery("as_double").lProgram.size(), 3);
}

TEST(xcompiler, preserves_add_grouping_in_computation_fingerprint) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE ax INTEGER, ay INTEGER STREAM a, 1 FILE 'a.txt'
        DECLARE bx INTEGER, by INTEGER STREAM b, 2 FILE 'b.txt'
        DECLARE cx INTEGER, cy INTEGER STREAM c, 3 FILE 'c.txt'
        SELECT a[_]*b[_]+c[_] STREAM x1 FROM (a+b)+c
        SELECT a[_]*b[_]+c[_] STREAM x2 FROM (b+a)+c
        SELECT a[_]*b[_]+c[_] STREAM x3 FROM (c+b)+a
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

#if RDB_OPT_SHARE_EQUIVALENT_SELECTS && RDB_OPT_COMMUTATIVE_ADD
  auto &x1 = instance.getQuery("x1");
  auto &x2 = instance.getQuery("x2");
  auto &x3 = instance.getQuery("x3");
  ASSERT_EQ(x1.lProgram.size(), 1);
  ASSERT_EQ(x2.lProgram.size(), 1);
  EXPECT_EQ(x1.lProgram.front().getStr_(), x2.lProgram.front().getStr_());
  EXPECT_EQ(x3.lProgram.size(), 3);
  EXPECT_FALSE(instance.exists("STREAM_ADD_b_a"));
  EXPECT_TRUE(instance.exists("STREAM_ADD_c_b"));
#else
  EXPECT_EQ(instance.getQuery("x1").lProgram.size(), 3);
  EXPECT_EQ(instance.getQuery("x2").lProgram.size(), 3);
  EXPECT_EQ(instance.getQuery("x3").lProgram.size(), 3);
#endif
}

TEST(xcompiler, toggles_substrate_deduplication) {
  // covers: compiler.compiler.10~1
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE av INTEGER STREAM a, 1 FILE 'a.txt'
        DECLARE bv INTEGER STREAM b, 1 FILE 'b.txt'
        SELECT * STREAM sum FROM a+b
        SELECT shifted[0] STREAM shifted FROM (a+b)>1
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

#if RDB_OPT_DEDUP_SUBSTRATES
  EXPECT_FALSE(instance.exists("STREAM_ADD_a_b"));
#else
  EXPECT_TRUE(instance.exists("STREAM_ADD_a_b"));
#endif
}

TEST(xcompiler, toggles_matched_hash_time_move_factorization) {
  // covers: compiler.compiler.10~1
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE av INTEGER STREAM A, 0.1 FILE 'a.txt'
        DECLARE bv INTEGER STREAM B, 0.2 FILE 'b.txt'
        SELECT * STREAM matched FROM (A>2)#(B>1)
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  // Nazwa substratu przesuniecia niesie wielkosc przesuniecia - `A>2` daje
  // STREAM_TIMEMOVE_2_A. Patrz compiler::composeStreamName().
#if RDB_OPT_FACTOR_MATCHED_HASH_TIMEMOVES
  EXPECT_TRUE(instance.exists("STREAM_HASH_A_B"));
  EXPECT_FALSE(instance.exists("STREAM_TIMEMOVE_2_A"));
  EXPECT_FALSE(instance.exists("STREAM_TIMEMOVE_1_B"));
#else
  EXPECT_FALSE(instance.exists("STREAM_HASH_A_B"));
  EXPECT_TRUE(instance.exists("STREAM_TIMEMOVE_2_A"));
  EXPECT_TRUE(instance.exists("STREAM_TIMEMOVE_1_B"));
#endif
}

TEST(xcompiler, does_not_rewrite_existing_queries_during_import) {
  // covers: compiler.compiler.12~1
  qTree live;
  auto [baseParseResult, baseKeyword, baseStream] = parserRQLString(live, R"(
        SUBSTRAT 'memory'
        DECLARE ax INTEGER, ay INTEGER STREAM a, 1 FILE 'a.txt'
        DECLARE bx INTEGER, by INTEGER STREAM b, 2 FILE 'b.txt'
        SELECT a[_]*b[_] STREAM c1 FROM a+b
      )");
  ASSERT_EQ(baseParseResult, "OK");

  compiler liveCompiler(live);
  ASSERT_EQ(liveCompiler.compile(), "OK");
  ASSERT_EQ(live.getQuery("c1").lProgram.size(), 3);

  qTree importedPlan                                    = live;
  auto [importParseResult, importKeyword, importStream] = parserRQLString(importedPlan, "SELECT a[_]*b[_] STREAM c2 FROM b+a");
  ASSERT_EQ(importParseResult, "OK");

  compiler importedCompiler(importedPlan);
  ASSERT_EQ(importedCompiler.compile(), "OK");
  auto importedIds = liveCompiler.importFrom(importedPlan);
  ASSERT_FALSE(importedIds.empty());
  ASSERT_EQ(liveCompiler.compile(), "OK");

  EXPECT_EQ(live.getQuery("c1").lProgram.size(), 3);
  ASSERT_TRUE(live.exists("c2"));
  EXPECT_EQ(live.getQuery("c2").lProgram.size(), 3);
}

// Ogon strumienia (query::startupLatency): liczba poczatkowych slotow wlasnego interwalu bez
// zdefiniowanego wyniku. Jest obserwowalna semantyka runtime, a nie prefiks rekordow-zastepnikow.
TEST(xcompiler, computes_startup_latency) {
  // covers: compiler.compiler.7~1
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        DECLARE value INTEGER STREAM a, 1/10 FILE 'a.txt'
        DECLARE value INTEGER STREAM b, 1/5  FILE 'b.txt'
        DECLARE value INTEGER STREAM c, 1/10 FILE 'c.txt'
        DECLARE value INTEGER STREAM a35, 3/100   FILE 'a.txt'
        DECLARE value INTEGER STREAM b35, 1/20    FILE 'b.txt'
        DECLARE value INTEGER STREAM a32, 3/100   FILE 'a.txt'
        DECLARE value INTEGER STREAM b32, 1/50    FILE 'b.txt'
        DECLARE value INTEGER STREAM a711, 7/100  FILE 'a.txt'
        DECLARE value INTEGER STREAM b711, 11/100 FILE 'b.txt'
        DECLARE value INTEGER STREAM a160, 4/25   FILE 'a.txt'
        DECLARE value INTEGER STREAM b147, 147/1000 FILE 'b.txt'
        DECLARE x INTEGER, y INTEGER, z INTEGER STREAM wide, 1/10 FILE 'a.txt'
        DECLARE value INTEGER STREAM subsrc, 1/10 FILE 'a.txt'
        SELECT a[0]+0 STREAM mid       FROM a
        SELECT * STREAM shifted        FROM mid>3
        SELECT * STREAM shifted_twice  FROM shifted>2
        SELECT * STREAM hash_slow_snd  FROM a#b
        SELECT * STREAM hash_fast_snd  FROM b#a
        SELECT * STREAM hash_equal     FROM a#c
        SELECT * STREAM hash_3_5       FROM a35#b35
        SELECT * STREAM hash_3_2       FROM a32#b32
        SELECT * STREAM hash_7_11      FROM a711#b711
        SELECT * STREAM hash_160_147   FROM a160#b147
        SELECT * STREAM added          FROM a+c
        SELECT * STREAM agse4          FROM a@(1,4)
        SELECT * STREAM agse4_mirror   FROM a@(1,-4)
        SELECT * STREAM sub_declared   FROM a-1/5
        SELECT * STREAM sub_computed   FROM mid-1/5
        SELECT * STREAM sub_fractional FROM mid-3/20
        SELECT * STREAM reduced        FROM agse4.sumc
        SELECT * STREAM wide_shifted   FROM wide>1
        SELECT * STREAM wide_nested    FROM wide_shifted@(1,2)
        SELECT * STREAM sub_same       FROM subsrc-1/10
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  // Zrodlo deklarowane emituje od pierwszego slotu.
  EXPECT_EQ(instance.getQuery("a").startupLatency, 0);
  // Przepisanie bez operatora nie wnosi opoznienia.
  EXPECT_EQ(instance.getQuery("mid").startupLatency, 0);
  // tau_N to N slotow opoznienia, kumulowanych wzdluz lancucha - ale po przestemplowaniu
  // to opoznienie jest ORIGIN, nie ogonem: rekord n ma tresc rekordu n-N, wiec rekordy ponizej
  // N nie maja definicji. Ogon wynosi max(0, W_src - N): rekord n-N jest STARSZY od biezacego,
  // wiec producent o ogonie nie wiekszym od N nie kaze na niego czekac ani slotu.
  EXPECT_EQ(instance.getQuery("shifted").startupLatency, 0);
  EXPECT_EQ(instance.getQuery("shifted").logicalOrigin, 3);
  EXPECT_EQ(instance.getQuery("shifted_twice").startupLatency, 0);
  EXPECT_EQ(instance.getQuery("shifted_twice").logicalOrigin, 5);
  // phi: ogon obejmuje najgorsza faze odczytu drugiego argumentu w jednym okresie.
  // Dla zredukowanego delta1/delta2=p/q wynosi ceil((p+q-1)/p).
  EXPECT_EQ(instance.getQuery("hash_slow_snd").startupLatency, 2);
  EXPECT_EQ(instance.getQuery("hash_fast_snd").startupLatency, 1);
  EXPECT_EQ(instance.getQuery("hash_equal").startupLatency, 1);
  EXPECT_EQ(instance.getQuery("hash_3_5").startupLatency, 3);
  EXPECT_EQ(instance.getQuery("hash_3_2").startupLatency, 2);
  EXPECT_EQ(instance.getQuery("hash_7_11").startupLatency, 3);
  EXPECT_EQ(instance.getQuery("hash_160_147").startupLatency, 2);
  // Suma o zgodnych interwalach i zerowych ogonach zrodel nie wnosi opoznienia.
  EXPECT_EQ(instance.getQuery("added").startupLatency, 0);
  // AGSE po przestemplowaniu na koniec przedzialu: rekord n obejmuje pozycje
  // n-3 ... n, wiec czeka wylacznie na pole najnowsze (pozycja n), dostepne w
  // jego wlasnym slocie - ogon 0. Czekanie na komplet okna przeszlo do origin:
  // pierwsze pelne okno konczy sie na pozycji 3, czyli O = ceil(3/1) = 3.
  // Liczba i tresc emitowanych rekordow sie nie zmienia, zmienia sie ich indeks
  // logiczny - i to on naprawia zlaczenie okna z wlasnym zrodlem.
  EXPECT_EQ(instance.getQuery("agse4").startupLatency, 0);
  EXPECT_EQ(instance.getQuery("agse4").logicalOrigin, 3);
  // Znak dlugosci jest wylacznie konwencja kolejnosci pol - ogon i origin te same.
  EXPECT_EQ(instance.getQuery("agse4_mirror").startupLatency, 0);
  EXPECT_EQ(instance.getQuery("agse4_mirror").logicalOrigin, 3);
  // Różnica nie ma własnego członu: ogon wynika z kresu fazy odczytu, a ten po podzieleniu
  // przez iloraz taktów daje zero zarówno dla producenta deklarowanego, jak i obliczanego.
  // Do 2026-08-18 stały tu jedynki - dawna reguła dokładała slot deklaracji zawsze,
  // a fazę 3/2 traktowała jako pełne oczekiwanie (K24: zgodność 19,1%).
  EXPECT_EQ(instance.getQuery("sub_declared").startupLatency, 0);
  EXPECT_EQ(instance.getQuery("sub_computed").startupLatency, 0);
  EXPECT_EQ(instance.getQuery("sub_fractional").startupLatency, 0);
  // Redukcja działa na bieżącej pełnej krotce i tylko propaguje ogon ORAZ origin.
  EXPECT_EQ(instance.getQuery("reduced").startupLatency, 0);
  EXPECT_EQ(instance.getQuery("reduced").logicalOrigin, 3);
  // Przesuniecie nad deklaracja: ogon producenta (0) i wlasne opoznienie w origin.
  EXPECT_EQ(instance.getQuery("wide_shifted").startupLatency, 0);
  EXPECT_EQ(instance.getQuery("wide_shifted").logicalOrigin, 1);
  // Okno 2-polowe nad producentem o szerokosci 3 i ogonie 0: najnowsze pole rekordu n
  // to pozycja n, czyli rekord producenta floor(n/3), okreslony w chwili
  // (floor(n/3)+1+0)*D_src; stad ogon ceil(1*3/1)-1 = 2.
  EXPECT_EQ(instance.getQuery("wide_nested").startupLatency, 2);
  // Origin: producent ma origin 1, wiec okno musi zmiescic i jego, i wlasna rozpietosc:
  // O = ceil((1*3 + 2 - 1)/1) = 4.
  EXPECT_EQ(instance.getQuery("wide_nested").logicalOrigin, 4);
  EXPECT_EQ(instance.maxCapacity.at("wide_shifted"), 2);
  EXPECT_EQ(instance.getQuery("sub_same").startupLatency, 0);
  // K24/P1: czlon pojemnosci zrodla roznicy to floor((1+Wout)*ratio) + prefetch
  // deklaracji, brany jako maksimum ze stara formula. Wartosc 3 pokrywala odleglosc
  // wsteczna tylko dla ilorazu 1 i 2; od ilorazu 3 odczyt wypadal poza historia
  // i dawal cichy rekord all-NULL.
  //
  // K24/H10 (2026-08-18): wynik spadl z 4 na 3, bo Wout tego wezla spadl z 1 na 0 wraz
  // z naprawa ogona `-`. Pojemnosc jest FUNKCJA ogona, wiec zawyzony ogon zawyzal tez
  // wymagana historie; formula sie nie zmienila. Kierunek jest bezpieczny, bo konsument
  // czyta te same rekordy, tylko zaczyna o slot wczesniej - potwierdza to model
  // pojemnosci kampanii (bramka badawcza, `ninja test_gate`).
  EXPECT_EQ(instance.maxCapacity.at("subsrc"), 3);
}

// Ogon `-`, `Θ` i `~Θ` po wyprowadzeniu postaci dokładnych (K24/H10, faza 3).
//
// Wartości oczekiwane pochodzą z NIEZALEŻNEGO modelu zdarzeniowego kampanii K24
// (rdb-experiment/investigation_K24H10/PHASE2.md §4), nie z postaci zamkniętej silnika.
// Cztery pierwsze przypadki zmieniają wynik wobec reguł sprzed 2026-08-18, piąty jest
// bramką regresyjną: tam slot jest prawdziwy i ma zostać. Trybem porażki tego testu jest
// powrót zawyżenia - zaniżenie łapie osobna bramka `EXPECT_GE` w ut_h10aGate.
TEST(xcompiler, exact_tail_for_subtract_and_dehash) {
  // covers: compiler.compiler.7~1
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        DECLARE value INTEGER STREAM s58,  5/8  FILE 'a.txt'
        DECLARE value INTEGER STREAM s12,  1/2  FILE 'a.txt'
        DECLARE value INTEGER STREAM s116, 1/16 FILE 'a.txt'
        SELECT * STREAM sub_decl    FROM s58-5/2
        SELECT * STREAM theta_int   FROM s12&1
        SELECT * STREAM theta_frac  FROM s12&3/2
        SELECT * STREAM sub_over    FROM theta_frac-2
        SELECT * STREAM theta_deep  FROM s116&1/6
        SELECT * STREAM ntheta_deep FROM theta_deep%1/5
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  // `-` nad deklaracją, iloraz 4: kres fazy zerowy, ogon zerowy (dawniej 1).
  EXPECT_EQ(instance.getQuery("sub_decl").startupLatency, 0);
  // `Θ` przy ilorazie całkowitym: własny ogon zerowy (dawniej 1).
  EXPECT_EQ(instance.getQuery("theta_int").startupLatency, 0);
  // `Θ` przy ilorazie ułamkowym: slot jest prawdziwy - bramka regresyjna.
  EXPECT_EQ(instance.getQuery("theta_frac").startupLatency, 1);
  // `-` nad składową obliczaną o ogonie 1: ogon nie dziedziczy się w skali 1:1 (dawniej 1).
  EXPECT_EQ(instance.getQuery("sub_over").startupLatency, 0);
  // `~Θ` nad składową o ogonie 1: dawna reguła zaokrąglała ogon składowej osobno i dawała 1.
  EXPECT_EQ(instance.getQuery("theta_deep").startupLatency, 1);
  EXPECT_EQ(instance.getQuery("ntheta_deep").startupLatency, 0);
}

// Pojemnosc bufora zrodla okna to odleglosc do najstarszego pola okna PLUS jeden:
// w buforze musza sie zmiescic oba konce zakresu. Regresja (plaski wykres detekcji
// QRS w examples/ecg): dla zrodla o szerokosci 1 odleglosc wypada calkowita, wiec
// zaokraglenie w gore dawalo o jeden rekord za malo - kolowy bufor MEMORY
// nadpisywal najstarsze pole okna rekordem najnowszym.
TEST(xcompiler, agse_capacity_covers_whole_window_over_computed_source) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        DECLARE value INTEGER STREAM src, 1 FILE 'a.txt'
        SELECT * STREAM win1     FROM src@(1,3)
        SELECT win1[0] STREAM mid FROM win1
        SELECT * STREAM win2     FROM mid@(1,3)
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  // Okno 3-polowe nad deklaracja o szerokosci 1: rekord n czyta pozycje n-2..n,
  // wiec czeka tylko na pozycje n - ogon 0, a niedefiniowalny poczatek to origin
  // ceil(2/1) = 2. Przepisanie (mid) propaguje jedno i drugie.
  EXPECT_EQ(instance.getQuery("win1").startupLatency, 0);
  EXPECT_EQ(instance.getQuery("win1").logicalOrigin, 2);
  EXPECT_EQ(instance.getQuery("mid").startupLatency, 0);
  EXPECT_EQ(instance.getQuery("mid").logicalOrigin, 2);
  // Okno nad producentem o szerokosci 1 i ogonie 0 rowniez nie czeka; origin sklada
  // sie z origin producenta i rozpietosci wlasnego okna: ceil((2*1 + 2)/1) = 4.
  EXPECT_EQ(instance.getQuery("win2").startupLatency, 0);
  EXPECT_EQ(instance.getQuery("win2").logicalOrigin, 4);
  // win2 czyta rekordy mid o indeksach n-2..n. W chwili emisji rekordu n=4 mid ma
  // wydane rekordy do indeksu 4, a najstarszy potrzebny to 2 - dystans 2, plus jeden
  // rekord na drugi koniec zakresu.
  EXPECT_EQ(instance.maxCapacity.at("mid"), 3);
}

// Tozsamosc R1 jest ROWNOSCIA WYNIKOW i NIEROWNOSCIA OPOZNIEN (`thm:shift-match`).
// Obie postaci zgadzaja sie co do interwalu, poczatku logicznego i ciagu rekordow,
// a strona prawa ma ogon NIE WIEKSZY od lewej - dla niektorych taktow scisle
// mniejszy. `def:observable` zada `Val(P) = Val(Q)` dokladnie, ale tylko
// `Lat(Q) <= Lat(P)`: przepisaniu wolno skrocic oczekiwanie, nigdy wydluzyc.
//
// Zadanie ROWNOSCI ogonow byloby wiec ostrzejsze niz relacja obserwowalnosci i
// odrzucaloby przepisanie, ktore teoria dopuszcza. Dokladnie tak oblala bramka
// `public_identity` kampanii K23 (znalezisko A, decyzja D1 z 2026-08-09,
// `research_plan.md` §14.20) - i dlatego test sprawdza nierownosc, nie rownosc.
//
// Przy R1 ON obie strony i tak schodza sie do jednego ksztaltu; niezmiennik jest
// nietrywialny dopiero przy R1 OFF, gdzie lewa ma ogon 2, a prawa 0.
TEST(xcompiler, shift_matching_identity_does_not_lengthen_startup_latency) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        DECLARE value INTEGER STREAM fa,  1/10 FILE 'a.txt'
        DECLARE value INTEGER STREAM fb,  1/5  FILE 'b.txt'
        DECLARE value INTEGER STREAM fa2, 1/10 FILE 'a.txt'
        DECLARE value INTEGER STREAM fb2, 1/5  FILE 'b.txt'
        SELECT * STREAM lhs FROM (fa>2)#(fb>1)
        SELECT * STREAM rhs FROM (fa2#fb2)>3
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  // Czesc wartosciowa: poczatek logiczny musi byc IDENTYCZNY po obu stronach - to on
  // niesie tozsamosc, w kazdej konfiguracji przelacznikow.
  EXPECT_EQ(instance.getQuery("lhs").logicalOrigin, instance.getQuery("rhs").logicalOrigin);
  // Czesc opoznieniowa: strona prawa (sfaktoryzowana) nie moze czekac DLUZEJ niz lewa.
  // Rownosc jest dozwolona i zachodzi przy R1 ON; przy R1 OFF nierownosc jest ostra
  // (2 wobec 0) i to jest przypadek przewidziany przez `thm:shift-match`, nie defekt.
  EXPECT_LE(instance.getQuery("rhs").startupLatency, instance.getQuery("lhs").startupLatency);
  // Ogon przeplotu to 2, ale tau_3 nad nim NIE dokłada nic i wręcz go pochłania:
  // W = max(0, 2 - 3) = 0. Rekord 3 niesie rekord 0 przeplotu, dostepny w chwili 3*Delta,
  // a slot 3 konczy sie w 4*Delta - czekac nie ma na co. Do 2026-08-07 stalo tu 2, bo
  // adresowanie wzgledne w fetchBack wymuszalo W = W_src (K24p §2.2).
  EXPECT_EQ(instance.getQuery("rhs").startupLatency, 0);
  EXPECT_EQ(instance.getQuery("rhs").logicalOrigin, 3);  // przesuniecie 2+1 slotow wyjscia
}

// Niezmiennik D3: przepisania planu nie zmieniaja nazw pol nazwanych strumieni uzytkownika.
//
// Scenariusz najbardziej narazony: deduplikacja scala substrat STREAM_ADD_s1_s2 z uzytkownikowym
// `mysum`, mimo ze ich schematy roznia sie NAZWAMI pol (predykat scalania porownuje tylko typ,
// dlugosc i krotnosc - i ma do tego prawo, bo scala wezly wewnetrzne). Po scaleniu `out` czyta
// z `mysum`, ale jego wlasny deskryptor musi pozostac nietkniety.
//
// Kontrola niepustosci sprawdzana mutacyjnie: wstrzykniecie zmiany nazwy pola w
// deduplicateSubstrats() konczy kompilacje bledem "changed observable field names".
TEST(xcompiler, rewrites_preserve_observable_field_names) {
  // covers: compiler.compiler.11~1
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        DECLARE a INTEGER STREAM s1, 1 FILE 'd1.dat'
        DECLARE b INTEGER STREAM s2, 1 FILE 'd2.dat'
        SELECT s1[0], s2[0] STREAM mysum FROM s1+s2
        SELECT out[0] STREAM out FROM (s1+s2)>1
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  auto fieldNames = [&instance](const std::string &id) {
    std::vector<std::string> names;
    for (const auto &f : instance.getQuery(id).lSchema)
      names.push_back(f.field_.rname);
    return names;
  };

  EXPECT_EQ(fieldNames("mysum"), (std::vector<std::string>{"mysum_0", "mysum_1"}));
  EXPECT_EQ(fieldNames("out"), (std::vector<std::string>{"out_0"}));

#if RDB_OPT_DEDUP_SUBSTRATES
  // Scalenie faktycznie zaszlo - inaczej test nie sprawdzalby niczego o przepisaniu.
  ASSERT_EQ(instance.getQuery("out").lProgram.front().getStr_(), "mysum");
  EXPECT_EQ(std::ranges::count_if(instance, [](const query &q) { return q.id.starts_with("STREAM_ADD_"); }), 0);
#endif
}

// Rozwiazywanie interwalow nie moze zalezec od kolejnosci planu.
//
// resolveStreamIntervals() liczy interwaly iteracyjnie; nierozwiazane zrodlo daje delte 0.
// Dwie sciezki przyjmowaly to zero bez zadania kolejnego przebiegu - program jednoelementowy
// (SELECT expr STREAM x FROM y) oraz STREAM_AGSE - wiec strumien dostawal interwal 0 na stale.
// Zaleznie od kolejnosci po coreInstance.sort() konczylo sie to albo zerowym mianownikiem,
// albo falszywym "Circular dependency": warunek konca (unresolvedCount >= prevUnresolved)
// wymagal SCISLEGO spadku licznika w kazdym przebiegu, czyli byl heurystyka postepu.
//
// Ten sam plan z 3 lancuchami kompilowal sie poprawnie, z 4, 5, 6, 8 i 12 - nie; z 7, 9, 10,
// 16, 20 i 32 znowu tak. Niemonotonicznosc w liczbie zapytan jest wlasnie objawem zaleznosci
// od kolejnosci, a nie od poprawnosci planu.
TEST(xcompiler, resolves_intervals_independently_of_plan_order) {
  // covers: compiler.compiler.6~1
  // Liczby lancuchow dobrane tak, by trafic w defekt: przy dyrektywach planu zawodzily
  // 4, 5, 6, 8 i 12, a 1, 2, 3, 7, 9, 10 i 11 przechodzily. Ta niemonotonicznosc jest
  // objawem zaleznosci od kolejnosci; pojedyncza liczba lancuchow bylaby krucha.
  for (int chains : {4, 5, 6, 8, 12}) {
    std::string source = "STORAGE 'temp'\nSUBSTRAT 'memory'\n";
    source += "DECLARE value INTEGER STREAM a, 1/10 FILE 'a.txt'\n";
    source += "DECLARE value INTEGER STREAM b, 1/5  FILE 'b.txt'\n";
    for (int j = 0; j < chains; ++j) {
      const std::string n = std::to_string(j);
      source += "SELECT * STREAM out" + n + " FROM (a>2)#(b>1)\n";
      source += "SELECT out" + n + "[0] STREAM proj" + n + " FROM out" + n + "\n";
      source += "SELECT * STREAM win" + n + " FROM proj" + n + "@(1,30)\n";
      source += "SELECT win" + n + "[0] STREAM avg" + n + " FROM win" + n + ".avg\n";
    }

    qTree instance;
    auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, source);
    ASSERT_EQ(parseResult, "OK") << "lancuchow: " << chains;

    compiler compilerInstance(instance);
    EXPECT_EQ(compilerInstance.compile(), "OK") << "lancuchow: " << chains;

    // Zerowy interwal jest drugim objawem tej samej wady: strumien nigdy nie zostal
    // rozwiazany, a mimo to przepuszczono go dalej - konczylo sie zerowym mianownikiem.
    for (const auto &q : instance)
      if (!q.isCompilerDirective()) EXPECT_NE(q.rInterval, 0) << "nierozwiazany interwal: " << q.id << ", lancuchow: " << chains;
  }
}

// Zluzowanie warunku konca nie moze uczynic detektora cykli slepym.
// str2 czyta samo siebie, wiec zaden przebieg nie rozwiaze go nigdy.
TEST(xcompiler, still_reports_true_circular_dependency) {
  // covers: compiler.compiler.1~1
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        DECLARE value INTEGER STREAM src, 1 FILE 'a.txt'
        SELECT * STREAM cycle FROM src + cycle
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  EXPECT_EQ(compilerInstance.compile(), "Circular dependency in stream definitions");
}

// Petla wlasna nad GOLYM odwolaniem - jedyny ksztalt samoodwolania, ktory NIE dochodzil do
// detektora cykli. compiler::expandSchemaWildcards() stoi przed resolveStreamIntervals(),
// a przy `FROM x` w strumieniu `x` iterowala po tej samej liscie `lSchema`, do ktorej
// dopisywala: `xretractor -c` nie wracalo w 120 s i roslo w pamieci do wyczerpania
// (pod `ulimit -v` konczylo sie `std::bad_alloc`).
TEST(xcompiler, self_reference_over_bare_stream_is_rejected) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        DECLARE value INTEGER STREAM src, 1 FILE 'a.txt'
        SELECT * STREAM x FROM x
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  EXPECT_EQ(compilerInstance.compile(), "Stream 'x' reads itself in its FROM clause; a stream cannot be its own producer");
}

// Zapadka na "uproszczenie" bramki powyzej do jednej reguly wyzej w kompilatorze.
//
// Kazdy INNY ksztalt samoodwolania ma w programie wiecej niz jeden token, wiec galaz
// `q.lProgram.size() == 1` sie nie wykonuje, plan dochodzi do resolveStreamIntervals()
// i zostaje odrzucony przez detektor cykli. Te dwa komunikaty NIE SA wymienne: gdyby
// ktos przeniosl detekcje przed expandSchemaWildcards(), ponizsze osiem przestaloby
// mowic o cyklu, a granica miedzy "brak postepu" i "czyta siebie" przesunelaby sie
// bez sladu w tescie.
TEST(xcompiler, other_self_reference_shapes_stay_with_the_cycle_detector) {
  for (const char *expression : {"x>1", "x-2", "x&2", "x%2", "x#x", "x+x", "x@(1,2)", "x.sumc"}) {
    qTree instance;
    const std::string plan = std::string(
                                 "DECLARE value INTEGER STREAM src, 1 FILE 'a.txt'\n"
                                 "SELECT * STREAM x FROM ") +
                             expression + "\n";
    auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, plan);
    ASSERT_EQ(parseResult, "OK") << "wyrazenie: " << expression;

    compiler compilerInstance(instance);
    EXPECT_EQ(compilerInstance.compile(), "Circular dependency in stream definitions") << "wyrazenie: " << expression;
  }
}

// Iloczyn interwalow wychodzil poza int juz dla licznikow rzedu 10^4, a
// boost::rational<int> nie wykrywa przepelnienia. Objawem byl niezwiazany
// komunikat walidacji planu ("faster div from slower source") dla planu, ktory
// jest poprawny. Interwaly liczone sa teraz w 64 bitach.
TEST(xcompiler, deep_dehash_chain_does_not_overflow_interval) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE value INTEGER STREAM src, 147/1000 FILE 'a.txt'
        SELECT * STREAM d1 FROM src&441/1000
        SELECT * STREAM d2 FROM d1&1029/2000
        SELECT * STREAM d3 FROM d2&9261/16000
        SELECT * STREAM d4 FROM d3&27783/16000
        SELECT * STREAM d5 FROM d4&83349/8000
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");
  EXPECT_EQ(instance.getQuery("d5").rInterval, boost::rational<int>(83349, 16000));
}

// Interwal, ktorego nie da sie zapisac w typie interwalu, musi dawac komunikat
// o zakresie - a nie cichy smiec ani komunikat o innej wadzie planu.
TEST(xcompiler, unrepresentable_interval_reports_range_error) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE value INTEGER STREAM src, 46341/46339 FILE 'a.txt'
        SELECT * STREAM wide FROM src&46342/46339
      )");
  ASSERT_EQ(parseResult, "OK");

  // Status planu, nie blad wewnetrzny: interwal wynika z tresci planu. Do 2026-10 zakres
  // zglaszal rzut std::out_of_range, ktorego compile() nie lapal.
  compiler compilerInstance(instance);
  const std::string status = compilerInstance.compile();
  EXPECT_NE(status.find("out of representable range"), std::string::npos) << status;
  EXPECT_FALSE(isInternalCompilerError(status)) << status;
}

// --- L5: nierozwiazany wezel planu nie moze degradowac po cichu ---------------------
//
// compiler::computeLogicalOrigin() i compiler::computeStartupLatency() konczyly sie
// petla, ktora dla wezla nieobecnego w mapie wynikow robila SPDLOG_WARN i przechodzila
// dalej. query::logicalOrigin i query::startupLatency maja wartosc domyslna 0, wiec taki
// wezel dostawal ZERO - rezim ZANIZAJACY, ten sam, ktory tabela dokladnosci ogona
// wyklucza dla wszystkich dziewieciu klas. Ostrzezenie szlo do logu, ktorego ctest nie
// czyta.
//
// Reguly „plan nie zostawia wezla nierozwiazanego" NIE DA SIE zlamac zapytaniem RQL:
// program klauzuli FROM ma 1, 2 albo 3 tokeny i zawsze zaczyna sie od PUSH_STREAM
// (kazdy inny ksztalt zatrzymuje wczesniej resolveStreamIntervals), a deklaracje
// i dyrektywy sa zaszczepiane zerem przed petla. Przeglad 233 ksztaltow planu nad
// wszystkimi dziewiecioma klasami nie znalazl ani jednego przypadku nierozwiazanego.
// Dlatego bramka wola requireResolvedForEveryNode() wprost, z mapa podana recznie -
// inaczej test broniacy tej reguly nie mialby jak jej naruszyc.

TEST(xcompiler, unresolved_node_is_a_compilation_error) {
  // covers: compiler.require-resolved-for-every-node.2~1, compiler.compiler.7~1
  qTree plan;
  plan.push_back(query(boost::rational<int>(1), "src"));
  plan.push_back(query(boost::rational<int>(1), "consumer"));

  // Mapa pokrywa producenta, ale nie konsumenta - dokladnie stan, w ktorym stara
  // wersja przepisywala konsumentowi ciche zero.
  const std::map<std::string, int> partial{{"src", 0}};

  // Status, nie smierc procesu (plaster A1 fazy 1) i nie wyjatek. Bramka pilnuje NIEZMIENNIKA
  // kompilatora, wiec status niesie przedrostek kInternalCompilerError - wolajacy odroznia blad
  // w tym kodzie od bledu planu uzytkownika. Do 2026-10 byl to rzut rdb::LogicError.
  const std::string status = requireResolvedForEveryNode(plan, partial, "test", "startup latency");
  EXPECT_TRUE(isInternalCompilerError(status)) << status;
  EXPECT_NE(status.find("unresolved startup latency for 'consumer'"), std::string::npos) << status;
}

// Kontrola aparatury do testu wyzej: przy komplecie wynikow bramka musi milczec.
// Bez niej test smierci przechodzilby takze dla bramki, ktora zabija zawsze.
TEST(xcompiler, complete_resolution_passes_the_gate) {
  // covers: compiler.require-resolved-for-every-node.1~1
  qTree plan;
  plan.push_back(query(boost::rational<int>(1), "src"));
  plan.push_back(query(boost::rational<int>(1), "consumer"));

  const std::map<std::string, int> complete{{"src", 0}, {"consumer", 3}};

  EXPECT_EQ(requireResolvedForEveryNode(plan, complete, "test", "startup latency"), "OK");
}

// Kontrola pozytywna na korpusie planow poprawnych: plan obejmujacy wszystkie dziewiec
// klas operatorow musi wyjsc z kompilatora bez ani jednego wezla nierozwiazanego.
//
// Trybem porazki tego testu jest status bledu wewnetrznego z compile(): requireResolvedForEveryNode()
// konczy kompilacje statusem z przedrostkiem kInternalCompilerError, zamiast zapisac ostrzezenie
// w logu i przejsc dalej. Kontrola mutacyjna (zaszczepienie deklaracji usuniete
// z computeStartupLatency) pokazuje, ze ten tryb porazki dziala.
TEST(xcompiler, every_node_of_a_nine_class_plan_is_resolved) {
  // covers: compiler.compiler.7~1
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE ax INTEGER, ay INTEGER STREAM a, 1/10 FILE 'a.txt'
        DECLARE bx INTEGER, by INTEGER STREAM b, 1/5  FILE 'b.txt'
        SELECT a[0] STREAM proj        FROM a
        SELECT * STREAM win            FROM a@(1,3)
        SELECT * STREAM red            FROM win.sumc
        SELECT * STREAM shifted        FROM proj>2
        SELECT * STREAM merged         FROM shifted+b
        SELECT * STREAM inter          FROM a#b
        SELECT * STREAM recovered_a    FROM inter&1/5
        SELECT * STREAM recovered_b    FROM inter%1/10
        SELECT * STREAM slower         FROM a-1/5
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  // Plan po kompilacji zawiera takze wezly wygenerowane (STREAM_*) - one rowniez
  // przechodza przez ta sama bramke, wiec korpus jest szerszy niz lista SELECT-ow.
  ASSERT_GE(instance.size(), 11u);
  for (const auto &q : instance) {
    EXPECT_GE(q.logicalOrigin, 0) << "origin ujemny dla " << q.id;
    EXPECT_GE(q.startupLatency, 0) << "ogon ujemny dla " << q.id;
  }
}

// --- F9/S3: odwolanie do skladnika przeplotu jest bledem kompilacji ------------------
//
// `A[0]` na liscie pol NIE znaczy „biezaca wartosc strumienia A" - znaczy pozycje
// w schemacie strumienia z FROM, liczona od miejsca wejscia A do zlaczenia (aliasowanie).
// Przeplot wymaga IDENTYCZNYCH schematow obu argumentow i wydaje jeden strumien o tym
// samym schemacie, wiec pozycja k skladnika lewego i pozycja k skladnika prawego to
// TA SAMA pozycja: compiler::localizeFieldOffsets() zeruje offsety obu skladnikow.
//
// Skutkiem bylo, ze `A[0]-B[0]` nad `A#B` kompilowalo sie po cichu do `roznica[0]-roznica[0]`,
// czyli tozsamosciowego zera, mimo ze A i B to rozne strumienie. Dwa syntaktycznie rozne
// odwolania dawaly tozsamy wynik i kompilator nie mowil o tym ani slowa. Odzyskanie
// skladnika ma w algebrze wlasny operator - rozplot & / % - a siegania po skladnik nazwa
// przez wezel # algebra nie przewiduje wcale.
//
// Rozstrzygniecie F9 (D-F1 = S3, 2026-08-09): takie odwolanie jest bledem kompilacji,
// nie wynikiem. Nie zmienia sie wartosc - odmawia sie planu.

TEST(xcompiler, interleave_constituent_reference_is_a_compilation_error) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/100 FILE 'a.txt'
        DECLARE v INTEGER STREAM b, 1/50  FILE 'b.txt'
        SELECT a[0]-b[0] STREAM roznica FROM a#b
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  const auto result = compilerInstance.compile();
  EXPECT_NE(result, "OK") << "odwolanie do skladnika przeplotu skompilowalo sie po cichu";
  EXPECT_NE(result.find("roznica"), std::string::npos) << "komunikat nie wskazuje strumienia: " << result;
}

// Ten sam defekt w ksztalcie z kampanii K23 (rodzina F9-X): odwolania siegaja skladnikow
// przez DWA wezly przeplotu ukryte w substratach generowanych przez kompilator, a klauzula
// FROM na wierzchu jest suma. Sciezka przechodzi przez collectTransitiveOffsets(), wiec
// bramka pilnujaca wylacznie bezposrednich argumentow by tego nie zlapala.
TEST(xcompiler, interleave_constituent_reference_is_rejected_through_substrates) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/100 FILE 'a.txt'
        DECLARE v INTEGER STREAM b, 1/50  FILE 'b.txt'
        DECLARE v INTEGER STREAM c, 1/100 FILE 'c.txt'
        DECLARE v INTEGER STREAM d, 1/50  FILE 'd.txt'
        SELECT a[0]*c[0]+b[0]*d[0] STREAM m1 FROM ((a>2)#(b>1)) + ((c>2)#(d>1))
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  EXPECT_NE(compilerInstance.compile(), "OK") << "ksztalt F9-X skompilowal sie po cichu";
}

// KONTROLA NEGATYWNA - bramka, ktora odrzuca takze plany poprawne, jest bezwartosciowa.
// Suma sklada schematy przez konkatenacje, wiec `a[0]` i `b[0]` maja ROZNE offsety
// i pozostaja rozroznialne. To jest udokumentowane aliasowanie (Pattern7) i musi dzialac.
TEST(xcompiler, sum_keeps_constituent_identity) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/100 FILE 'a.txt'
        DECLARE v INTEGER STREAM b, 1/50  FILE 'b.txt'
        SELECT a[0]-b[0] STREAM roznica FROM a+b
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  std::vector<int> offsets;
  for (const auto &q : instance)
    if (q.id == "roznica")
      for (const auto &f : q.lSchema)
        for (const auto &t : f.lProgram)
          if (t.getCommandID() == PUSH_ID) offsets.push_back(std::get<std::pair<std::string, int>>(t.getVT()).second);

  ASSERT_EQ(offsets.size(), 2u);
  EXPECT_NE(offsets[0], offsets[1]) << "suma zgubila tozsamosc skladnikow";
}

// KONTROLA NEGATYWNA - nad przeplotem legalne pozostaje odwolanie nazwa strumienia
// WYNIKOWEGO. Ono nie jest dwuznaczne: wskazuje pozycje w jedynym schemacie, jaki po #
// istnieje. Gdyby bramka odrzucala i to, odcielaby przeplot od listy pol w ogole.
TEST(xcompiler, interleave_allows_reference_by_output_stream_name) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/100 FILE 'a.txt'
        DECLARE v INTEGER STREAM b, 1/50  FILE 'b.txt'
        SELECT h[0]+1 STREAM h FROM a#b
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  EXPECT_EQ(compilerInstance.compile(), "OK");
}

// Ta sama utrata tozsamosci zapisana gola nazwa pola. `v` jest polem A, `w` polem B,
// wiec autor jawnie wskazal DWA rozne strumienie - a nad `A#B` oba odwolania trafialy
// na pozycje 0 tego samego schematu i roznica byla tozsamosciowym zerem. Bramka, ktora
// lapie `A[0]-B[0]`, ale przepuszcza `v-w`, nie zamyka defektu.
TEST(xcompiler, interleave_constituent_reference_is_rejected_for_bare_field_names) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/100 FILE 'a.txt'
        DECLARE w INTEGER STREAM b, 1/50  FILE 'b.txt'
        SELECT v-w STREAM roznica FROM a#b
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  EXPECT_NE(compilerInstance.compile(), "OK") << "gola nazwa pola skompilowala sie po cichu";
}

// KONTROLA NEGATYWNA do testu wyzej: nad suma gole nazwy pol pozostaja legalne i musza
// wskazywac ROZNE pozycje. Bez tej kontroli bramka odcinajaca gole nazwy w ogole
// przechodzilaby test wyzej, nic nie naprawiajac.
TEST(xcompiler, sum_allows_bare_field_names) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/100 FILE 'a.txt'
        DECLARE w INTEGER STREAM b, 1/50  FILE 'b.txt'
        SELECT v-w STREAM roznica FROM a+b
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  std::vector<int> offsets;
  for (const auto &q : instance)
    if (q.id == "roznica")
      for (const auto &f : q.lSchema)
        for (const auto &t : f.lProgram)
          if (t.getCommandID() == PUSH_ID) offsets.push_back(std::get<std::pair<std::string, int>>(t.getVT()).second);

  ASSERT_EQ(offsets.size(), 2u);
  EXPECT_NE(offsets[0], offsets[1]) << "suma zgubila tozsamosc przy golych nazwach pol";
}

TEST(xcompiler, interleave_constituent_named_field_is_rejected) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/100 FILE 'a.txt'
        DECLARE v INTEGER STREAM b, 1/50  FILE 'b.txt'
        SELECT a.v-b.v STREAM roznica FROM a#b
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  EXPECT_NE(compilerInstance.compile(), "OK") << "odwolanie A.pole do skladnika przeplotu przeszlo kompilacje";
}

TEST(xcompiler, interleave_constituent_index_wildcard_is_rejected) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/100 FILE 'a.txt'
        DECLARE v INTEGER STREAM b, 1/50  FILE 'b.txt'
        SELECT a[_]-b[_] STREAM roznica FROM a#b
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  EXPECT_NE(compilerInstance.compile(), "OK") << "odwolanie A[_] do skladnika przeplotu przeszlo kompilacje";
}

TEST(xcompiler, sum_allows_constituent_index_wildcards) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/100 FILE 'a.txt'
        DECLARE v INTEGER STREAM b, 1/50  FILE 'b.txt'
        SELECT a[_]-b[_] STREAM roznica FROM a+b
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  const auto &result = instance.getQuery("roznica");
  ASSERT_EQ(result.lSchema.size(), 1u);
  std::vector<int> offsets;
  for (const auto &t : result.lSchema.front().lProgram)
    if (t.getCommandID() == PUSH_ID) offsets.push_back(std::get<std::pair<std::string, int>>(t.getVT()).second);

  ASSERT_EQ(offsets.size(), 2u);
  EXPECT_NE(offsets[0], offsets[1]) << "suma zgubila tozsamosc przy A[_]";
}

// Dziki indeks jest POZYCJA listy SELECT, a nie calym jej ksztaltem: rozwija sie w miejscu,
// a pozycje stojace za nim zjezdzaja o tyle slotow, ile ich przybylo.
//
// Do 2026-08-31 expandIndexWildcards() zastepowalo `[_]`-em CALA liste pol i pilnowalo tego
// zalozenia asercja `lSchema.size() != 1`, wiec `SELECT x[_], y.k` przerywalo proces
// (`FATAL: ... requires exactly one schema field, got 2`) zamiast sie skompilowac.
TEST(xcompiler, index_wildcard_expands_in_place_beside_other_select_items) {
  // covers: compiler.compiler.6~1
  auto slotsOf = [](const query &q) {
    std::vector<int> slots;
    for (const auto &f : q.lSchema)
      for (const auto &t : f.lProgram)
        if (t.getCommandID() == PUSH_ID) slots.push_back(std::get<std::pair<std::string, int>>(t.getVT()).second);
    return slots;
  };
  auto namesOf = [](const query &q) {
    std::vector<std::string> names;
    for (const auto &f : q.lSchema)
      names.push_back(f.field_.rname);
    return names;
  };

  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER, w INTEGER STREAM a, 1/100 FILE 'a.txt'
        DECLARE k INTEGER STREAM b, 1/100 FILE 'b.txt'
        SELECT a[_], b.k STREAM przed FROM a+b
        SELECT b.k, a[_] STREAM po FROM a+b
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  // Rozwiniecie dwoch pol `a` plus jedno pole `b` - i w tej kolejnosci, w jakiej stoja w SELECT.
  EXPECT_EQ(slotsOf(instance.getQuery("przed")), (std::vector<int>{0, 1, 2}));
  EXPECT_EQ(slotsOf(instance.getQuery("po")), (std::vector<int>{2, 0, 1}));

  // Nazwy sa przenumerowane po POZYCJI w rozwinietej liscie, bo rozwiniecie przesuwa reszte.
  EXPECT_EQ(namesOf(instance.getQuery("przed")), (std::vector<std::string>{"przed_0", "przed_1", "przed_2"}));
  EXPECT_EQ(namesOf(instance.getQuery("po")), (std::vector<std::string>{"po_0", "po_1", "po_2"}));
}

// Straz przy deskryptorze: dla listy JEDNOPOZYCYJNEJ - jedynego ksztaltu, ktory ten przebieg
// obslugiwal do 2026-08-31 - nazwy pol musza wyjsc dokladnie takie jak dawniej, inaczej
// przenumerowanie zmienialoby `.desc` istniejacych planow.
TEST(xcompiler, sole_index_wildcard_keeps_its_historical_field_names) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER, w INTEGER STREAM a, 1/100 FILE 'a.txt'
        SELECT a[_] STREAM samo FROM a
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  const auto &schema = instance.getQuery("samo").lSchema;
  ASSERT_EQ(schema.size(), 2u);
  EXPECT_EQ(schema.front().field_.rname, "samo_0");
  EXPECT_EQ(schema.back().field_.rname, "samo_1");
}

TEST(xcompiler, interleave_constituent_qualified_wildcard_is_rejected) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/100 FILE 'a.txt'
        DECLARE v INTEGER STREAM b, 1/50  FILE 'b.txt'
        SELECT a.* STREAM wynik FROM a#b
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  EXPECT_NE(compilerInstance.compile(), "OK") << "odwolanie A.* do skladnika przeplotu przeszlo kompilacje";
}

TEST(xcompiler, interleave_allows_qualified_wildcard_by_output_stream_name) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/100 FILE 'a.txt'
        DECLARE v INTEGER STREAM b, 1/50  FILE 'b.txt'
        SELECT wynik.* STREAM wynik FROM a#b
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  EXPECT_EQ(compilerInstance.compile(), "OK");
}

TEST(xcompiler, rule_rejects_interleave_constituent_reference) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/100 FILE 'a.txt'
        DECLARE v INTEGER STREAM b, 1/50  FILE 'b.txt'
        SELECT * STREAM wynik FROM a#b
        RULE niejednoznaczna ON wynik WHEN a[0] > 0 DO DUMP -1 TO 0
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  EXPECT_NE(compilerInstance.compile(), "OK") << "RULE odwolujaca sie do skladnika przeplotu przeszla kompilacje";
}

// --- ZnA/uboczne: `>N` nalozone wprost na `@` psulo sterte -------------------------
//
// extractIntermediateStreams() wydziela operatory z klauzuli FROM do substratow. Liczbe
// poprzedzajacych tokenow, ktore operator konsumuje, ustalala CZARNA LISTA: wszystko poza
// `>N` i `-` uznawano za dwuargumentowe. `@` niesie jednak swoje parametry (krok, szerokosc)
// W SAMYM TOKENIE, wiec konsumuje JEDEN token - tak samo jak `>N`.
//
// Dla `(A@(1,4))>1` program ma trzy tokeny [PUSH_STREAM, STREAM_AGSE, STREAM_TIMEMOVE].
// Po wydzieleniu `@` i zdjeciu jego jedynego argumentu lista ma juz tylko [STREAM_TIMEMOVE],
// a kod siegal po drugi argument: dereferencjonowal WARTOWNIKA listy i go kasowal. Skutkiem
// bylo uszkodzenie sterty - `SIGSEGV` albo `free(): invalid size`, zaleznie od parametrow -
// ujawniane dopiero w qTree::topologicalSort() jako odczyt zwolnionej pamieci.
//
// Defekt jest WCZESNIEJSZY niz naprawa F9: odtworzony na `ebd8aab` (abort) i `530c80e`
// (SIGSEGV). Zaden test ani plan integracyjny nie zestawial `@` z `>N` w jednej klauzuli
// FROM, wiec `ctest` 186/186 tego nie lapal - to byla luka pokrycia, nie tylko defekt.
//
// TRYBEM PORAZKI TEGO TESTU JEST SMIERC PROCESU, nie asercja: przed naprawa binarka testu
// przerywa sie w tym miejscu.

TEST(xcompiler, shift_over_agse_in_one_from_clause_does_not_corrupt_heap) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/100 FILE 'a.txt'
        SELECT * STREAM m FROM (a@(1,4))>2
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");
  EXPECT_TRUE(instance.exists("m"));
}

// KONTROLA POZYTYWNA - sam brak wywrotki nie wystarczy. Postac jednoklauzulowa musi dac
// DOKLADNIE ten sam brzeg co rownowazna postac dwuetapowa, ktora dzialala takze przed
// naprawa. Bez tej kontroli przechodzilaby rowniez „naprawa”, ktora tylko przestaje
// kasowac wartownika, ale gubi argument albo przesuwa origin.
TEST(xcompiler, shift_over_agse_matches_the_two_step_form) {
  auto boundaryOf = [](const char *rql, const char *name) {
    qTree instance;
    auto [parseResult, kw, sn] = parserRQLString(instance, rql);
    EXPECT_EQ(parseResult, "OK");
    compiler compilerInstance(instance);
    EXPECT_EQ(compilerInstance.compile(), "OK");
    const auto &q = instance.getQuery(name);
    return std::make_pair(q.logicalOrigin, q.startupLatency);
  };

  const auto oneClause = boundaryOf(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/100 FILE 'a.txt'
        SELECT * STREAM m FROM (a@(1,4))>2
      )",
                                    "m");
  const auto twoStep   = boundaryOf(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/100 FILE 'a.txt'
        SELECT * STREAM w FROM a@(1,4)
        SELECT * STREAM m FROM w>2
      )",
                                    "m");

  EXPECT_EQ(oneClause.first, twoStep.first) << "origin rozny miedzy postacia jedno- i dwuetapowa";
  EXPECT_EQ(oneClause.second, twoStep.second) << "ogon rozny miedzy postacia jedno- i dwuetapowa";
}

// Uszkodzony program pośredni nie może cofnąć iteratora przed begin(). Operator binarny
// bez operandów ma zostać odrzucony przed próbą wycięcia zakresu z listy tokenów.
TEST(xcompiler, malformed_intermediate_operator_is_rejected_before_iterator_underflow) {
  // covers: compiler.compiler.1~1
  qTree instance;
  query malformed(boost::rational<int>(1), "malformed");
  malformed.lProgram.emplace_back(STREAM_HASH);
  malformed.lProgram.emplace_back(STREAM_TIMEMOVE);
  instance.push_back(malformed);

  // Niezmiennik kompilatora wychodzi Z compile() statusem z przedrostkiem kInternalCompilerError.
  // Blad w samym kompilatorze ma dolecie tam, gdzie wolajacy rozpozna go jako InternalError,
  // a nie wrocic do klienta jako "twoje zapytanie jest zle". Do 2026-10 byl to rzut LogicError.
  compiler compilerInstance(instance);
  const std::string status = compilerInstance.compile();
  EXPECT_TRUE(isInternalCompilerError(status)) << status;
  EXPECT_NE(status.find("operator 'STREAM_HASH' in query 'malformed' has 0 preceding tokens, needs 2"), std::string::npos)
      << status;
}

// --- Issue 236: reduktor w postaci funkcyjnej SUMC()/MIN()/MAX()/AVG() ------------
//
// Postac przyrostkowa `.sumc` siega tylko po operand poziomu postfiksowego, wiec okno
// trzeba bylo zmaterializowac osobnym, nazwanym zapytaniem. Postac funkcyjna domyka
// argument wlasnymi nawiasami, wiec ta sama para miesci sie w jednym zapytaniu. To zmiana
// WYLACZNIE w kompilacji: extractIntermediateStreams() rozbija program z powrotem
// na dwa wezly, wiec DAG ma byc identyczny.

namespace {

/// Program klauzuli FROM jako tekst - do porownan ksztaltu planu.
std::string fromProgram(query &q) {
  std::ostringstream out;
  for (auto &t : q.lProgram)
    out << t << ";";
  return out.str();
}

/// Kompiluje RQL i zwraca plan. Blad kompilacji jest bledem testu.
qTree compilePlan(const std::string &rql) {
  qTree instance;
  auto [parseResult, keyword, streamName] = parserRQLString(instance, rql);
  EXPECT_EQ(parseResult, "OK");
  compiler compilerInstance(instance);
  EXPECT_EQ(compilerInstance.compile(), "OK");
  return instance;
}

}  // namespace

// Rdzen zgloszenia. Jedno zapytanie `FROM SUMC(sq@(125,1000))` ma dac DOKLADNIE ten plan,
// co para zapytan z nazwanym oknem - az do brzegu (origin, ogon) i deskryptora wyjscia.
// Rozna jest tylko nazwa wezla okna: uzytkownik nadal moze ja nadac sam, ale nie musi.
TEST(xcompiler, stream_function_matches_the_two_step_form) {
  // covers: compiler.compiler.5~1
  auto oneClause = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/500 FILE 'a.txt'
        SELECT v*v STREAM sq FROM a
        SELECT * STREAM s FROM SUMC(sq@(125,1000))
      )");
  auto twoStep   = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/500 FILE 'a.txt'
        SELECT v*v STREAM sq FROM a
        SELECT * STREAM w FROM sq@(125,1000)
        SELECT * STREAM s FROM w.sumc
      )");

  auto &oneResult = oneClause.getQuery("s");
  auto &twoResult = twoStep.getQuery("s");

  EXPECT_EQ(oneResult.rInterval, twoResult.rInterval);
  EXPECT_EQ(oneResult.logicalOrigin, twoResult.logicalOrigin);
  EXPECT_EQ(oneResult.startupLatency, twoResult.startupLatency);
  EXPECT_EQ(oneResult.descriptorFrom(oneClause), twoResult.descriptorFrom(twoStep));

  // Wezel okna powstaje jako substrat kompilatora, a nie znika: rachunek brzegu
  // ma na czym stanac. Nazwa niesie parametry okna - patrz composeStreamName().
  ASSERT_TRUE(oneClause.exists("STREAM_AGSE_125_1000_sq"));
  auto &window = oneClause.getQuery("STREAM_AGSE_125_1000_sq");
  EXPECT_TRUE(window.isSubstrat);
  EXPECT_EQ(fromProgram(window), "PUSH_STREAM(sq);STREAM_AGSE(125,1000);");
  EXPECT_EQ(fromProgram(oneResult), "PUSH_STREAM(STREAM_AGSE_125_1000_sq);STREAM_SUM(0);");

  // Brzeg wezla okna tez musi sie zgadzac, nie tylko brzeg wyniku - inaczej rownosc
  // na `s` mogla by wyjsc z dwoch bledow znoszacych sie nawzajem.
  auto &namedWindow = twoStep.getQuery("w");
  EXPECT_EQ(window.rInterval, namedWindow.rInterval);
  EXPECT_EQ(window.logicalOrigin, namedWindow.logicalOrigin);
  EXPECT_EQ(window.startupLatency, namedWindow.startupLatency);
}

// Reduktor jest zwyklym operatorem klauzuli FROM, wiec sklada sie z pozostalymi.
// SUMC(x)+SUMC(y) jest tu przypadkiem wprost zamowionym: `+` laczy dwa WYNIKI
// reduktorow, wiec kazdy z nich musi wczesniej trafic do wlasnego substratu.
TEST(xcompiler, stream_functions_compose_with_other_from_operators) {
  auto plan = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/500 FILE 'a.txt'
        DECLARE w INTEGER STREAM b, 1/500 FILE 'b.txt'
        SELECT * STREAM p FROM SUMC(a@(125,1000))+SUMC(b@(125,1000))
        SELECT * STREAM q FROM MIN(a)>2
        SELECT * STREAM r FROM AVG(SUMC(a))
        SELECT * STREAM t FROM MIN(a)#(MAX(b))
        SELECT * STREAM u FROM SUMC(a+b)
      )");

  // Kazdy wezel planu ma po wydzieleniu DOKLADNIE jeden operator - tego wymaga
  // wykonanie (GetArgs odrzuca program dluzszy niz trzy tokeny).
  for (auto &q : plan)
    if (!q.isDeclaration() && !q.isCompilerDirective()) EXPECT_LE(q.lProgram.size(), 3u) << "wezel " << q.id;

  EXPECT_EQ(fromProgram(plan.getQuery("p")),
            "PUSH_STREAM(STREAM_SUM_STREAM_AGSE_125_1000_a);PUSH_STREAM(STREAM_SUM_STREAM_AGSE_125_1000_b);STREAM_ADD(0);");
  EXPECT_EQ(fromProgram(plan.getQuery("q")), "PUSH_STREAM(STREAM_MIN_a);STREAM_TIMEMOVE(2);");
  EXPECT_EQ(fromProgram(plan.getQuery("r")), "PUSH_STREAM(STREAM_SUM_a);STREAM_AVG(0);");
  EXPECT_EQ(fromProgram(plan.getQuery("t")), "PUSH_STREAM(STREAM_MIN_a);PUSH_STREAM(STREAM_MAX_b);STREAM_HASH(0);");
  EXPECT_EQ(fromProgram(plan.getQuery("u")), "PUSH_STREAM(STREAM_ADD_a_b);STREAM_SUM(0);");
}

// Postac przyrostkowa jest wygaszana, ale dopoki dziala, ma dawac TEN SAM plan.
TEST(xcompiler, deprecated_dot_notation_matches_the_function_form) {
  auto dotted = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/500 FILE 'a.txt'
        SELECT * STREAM s FROM a.sumc
      )");
  auto called = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/500 FILE 'a.txt'
        SELECT * STREAM s FROM SUMC(a)
      )");

  EXPECT_EQ(fromProgram(dotted.getQuery("s")), fromProgram(called.getQuery("s")));
  EXPECT_EQ(dotted.getQuery("s").descriptorFrom(dotted), called.getQuery("s").descriptorFrom(called));
}

// `(a.sumc)>2` konczylo sie zabiciem procesu w computeRequiredCapacities: program
// [PUSH_STREAM, STREAM_SUM, STREAM_TIMEMOVE] nie byl uznawany za wymagajacy redukcji,
// bo isReductionRequired() nie liczyl reduktorow. Ten sam brak przewracal forme funkcyjna
// nad oknem, czyli caly sens zgloszenia. TRYBEM PORAZKI JEST SMIERC PROCESU.
TEST(xcompiler, reducer_over_another_from_operator_is_extracted_not_fatal) {
  auto plan = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/500 FILE 'a.txt'
        SELECT * STREAM m FROM (a.sumc)>2
      )");
  ASSERT_TRUE(plan.exists("STREAM_SUM_a"));
  EXPECT_EQ(fromProgram(plan.getQuery("m")), "PUSH_STREAM(STREAM_SUM_a);STREAM_TIMEMOVE(2);");
}

// --- Nazwa substratu musi identyfikowac wezel ------------------------------------
//
// Kolizja skladania nazw jest bledem planu przed sortowaniem po id (#474). Wczesniej
// drugi program znikal, wiec nawet pozniejsza kontrola kolizji nie widziala defektu.
TEST(xcompiler, refuses_colliding_substrate_programs_before_topological_sort) {
  // covers: compiler.compiler.5~1
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "DECLARE v INTEGER STREAM A_B, 1 BINFILE 'ab.bin'\n"
                          "DECLARE v INTEGER STREAM C, 1 BINFILE 'c.bin'\n"
                          "DECLARE v INTEGER STREAM A, 2 BINFILE 'a.bin'\n"
                          "DECLARE v INTEGER STREAM B_C, 2 BINFILE 'bc.bin'\n"
                          "SELECT * STREAM first FROM (A_B + C)>1\n"
                          "SELECT * STREAM second FROM (A + B_C)>1\n")
                .status,
            "OK");
  compiler cm(plan);
  EXPECT_EQ(cm.compile(), "Substrate name 'STREAM_ADD_A_B_C' denotes two different programs");
}

// Do 2026-08-29 nazwa skladala sie z operatora i operandow, BEZ parametru operatora.
// Dwa rozne okna nad tym samym zrodlem dawaly wiec jeden substrat STREAM_AGSE_a,
// a drugie zapytanie po cichu liczylo okno pierwszego. Defekt byl osiagalny juz przez
// `(a@(k,L))>N`, ale forma funkcyjna czyni go typowym, bo SUMC(x@(...)) obok AVG(x@(...))
// to zwykly zapis. TESTEM JEST ROZNICA WYNIKU, nie sama liczba wezlow: interwaly
// i brzegi obu galezi musza zostac rozne.
TEST(xcompiler, distinct_windows_over_one_source_get_distinct_substrates) {
  auto plan = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/500 FILE 'a.txt'
        SELECT * STREAM m1 FROM SUMC(a@(1,4))
        SELECT * STREAM m2 FROM SUMC(a@(2,8))
      )");

  ASSERT_TRUE(plan.exists("STREAM_AGSE_1_4_a"));
  ASSERT_TRUE(plan.exists("STREAM_AGSE_2_8_a"));
  EXPECT_EQ(fromProgram(plan.getQuery("STREAM_AGSE_1_4_a")), "PUSH_STREAM(a);STREAM_AGSE(1,4);");
  EXPECT_EQ(fromProgram(plan.getQuery("STREAM_AGSE_2_8_a")), "PUSH_STREAM(a);STREAM_AGSE(2,8);");
  EXPECT_NE(plan.getQuery("m1").rInterval, plan.getQuery("m2").rInterval);
}

// Identyczne wezly nadal maja sie scalac - parametr w nazwie nie moze wylaczyc
// deduplikacji, bo wtedy naprawa kolizji kosztowalaby powielenie planu.
TEST(xcompiler, identical_windows_over_one_source_still_share_one_substrate) {
  auto plan = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/500 FILE 'a.txt'
        SELECT * STREAM m1 FROM SUMC(a@(1,4))
        SELECT * STREAM m2 FROM AVG(a@(1,4))
      )");

  EXPECT_EQ(std::ranges::count_if(plan, [](const query &q) { return q.id.starts_with("STREAM_AGSE_"); }), 1);
  EXPECT_TRUE(plan.exists("STREAM_AGSE_1_4_a"));
}

namespace {

/// Sloty rekordu wejsciowego czytane przez pola zapytania `id`, po localizeFieldOffsets().
std::vector<int> fieldSlots(qTree &plan, const std::string &id) {
  std::vector<int> slots;
  for (const auto &f : plan.getQuery(id).lSchema)
    for (const auto &t : f.lProgram)
      if (t.getCommandID() == PUSH_ID) slots.push_back(std::get<std::pair<std::string, int>>(t.getVT()).second);
  return slots;
}

}  // namespace

// Nazwa stoi w FROM dwa razy - wprost i pod innym operatorem. Operand stojacy wprost wskazuje
// wlasna pozycje: `SELECT *` odwoluje sie do operandow po nazwie, wiec kazda inna odpowiedz
// przestawia mu kolumny. Do 2026-09-18 `bar + MAX(bar)` czytalo `bar` spod reduktora (sloty
// 3..5 rekordu o 4 slotach - FATAL w wykonaniu), a `src + src>1` i `src>1 + src` dawaly dwie
// kopie strumienia przesunietego.
TEST(xcompiler, direct_operand_keeps_its_own_slots_beside_a_nested_occurrence) {
  auto reduced = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER[3] STREAM bar, 1/50 FILE 'a.txt'
        SELECT * STREAM chk FROM bar + MAX(bar)
      )");
  EXPECT_EQ(fieldSlots(reduced, "chk"), (std::vector<int>{0, 1, 2, 3}));

  for (const auto *from : {"src + src>1", "src>1 + src"}) {
    auto shifted = compilePlan(std::format(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM src, 1/50 FILE 'a.txt'
        SELECT * STREAM chk FROM {}
      )",
                                           from));
    EXPECT_EQ(fieldSlots(shifted, "chk"), (std::vector<int>{0, 1})) << from;
  }
}

// Nazwa osiagalna wylacznie przez dwa rozne okna. Kontrola zakresu (sourceSpanIn) i offset
// (collectTransitiveOffsets) musza wskazac TO SAMO wystapienie - pierwsze. Do 2026-09-18
// zakres mierzyl pierwsze okno (5 slotow), a offset bral drugie: `src[4]` przechodzilo
// kontrole i czytalo slot 9 rekordu o 8 slotach.
TEST(xcompiler, range_check_and_offset_agree_on_a_name_reached_twice) {
  auto plan = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM src, 1/50 FILE 'a.txt'
        SELECT src[4] STREAM chk FROM src@(1,5) + src@(2,3)
      )");
  EXPECT_EQ(fieldSlots(plan, "chk"), (std::vector<int>{4}));
}

// Nazwa substratu jest zarazem nazwa artefaktu na dysku, wiec musi byc identyfikatorem.
// `-` liczby ujemnej idzie na "N", a `/` liczby wymiernej na "_" - do 2026-08-29 nazwa
// substratu `&` niosla kreske ulamkowa, czyli separator sciezki, wprost z token::getStr_().
TEST(xcompiler, substrate_names_stay_identifiers) {
  // covers: compiler.compiler.5~1
  auto plan = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/500 FILE 'a.txt'
        DECLARE w INTEGER STREAM b, 1/500 FILE 'b.txt'
        SELECT * STREAM g FROM (a-1/4)>1
        SELECT * STREAM h FROM ((a#b)&2)>1
        SELECT * STREAM i FROM SUMC(a@(1,-10))
      )");

  for (auto &q : plan) {
    if (!q.isSubstrat) continue;
    EXPECT_TRUE(std::ranges::all_of(q.id, [](unsigned char c) { return std::isalnum(c) != 0 || c == '_'; }))
        << "nazwa substratu nie jest identyfikatorem: " << q.id;
  }
  EXPECT_TRUE(plan.exists("STREAM_SUBTRACT_1_4_a"));
  EXPECT_TRUE(plan.exists("STREAM_AGSE_1_N10_a"));
  // `&` niesie swoj parametr jako OPERAND, nie w tokenie operatora, wiec liczba wymierna
  // stoi na koncu nazwy - po nazwie strumienia, a nie po nazwie operatora.
  EXPECT_TRUE(plan.exists("STREAM_DEHASH_DIV_STREAM_HASH_a_b_2_1"));
}

namespace {

/// Parsuje `rql` i zwraca {status, diagnostyka wypisana na stderr}.
///
/// Do 2026-09-05 blad skladni konczyl proces przez exit(EPERM), wiec te testy pisalo sie
/// przez EXPECT_EXIT, a tresc komunikatu ogladalo sie w wydruku umierajacego procesu.
/// Parser wraca teraz Z TRESCIA bledu w statusie, a ten sam komunikat idzie dodatkowo na
/// stderr - badamy obie drogi, bo sa niezalezne: status jest jedynym kanalem docierajacym
/// do KLIENTA (xqry -a, xqry --reset), stderr jedynym sladem po stronie serwera.
/// Asercje na status sprawdzaja fragment tresci, nie rownosc: tekst pochodzi z ANTLR-a
/// i moze sie zmienic przy przebudowie gramatyki, a pilnowana wlasnosc to "przyczyna
/// dojechala", nie "dojechala konkretna literowka".
std::pair<std::string, std::string> parseCapturingStderr(const std::string &rql) {
  qTree instance;
  testing::internal::CaptureStderr();
  auto [parseResult, keyword, name] = parserRQLString(instance, rql);
  return {parseResult, testing::internal::GetCapturedStderr()};
}

}  // namespace

// MIN/MAX/AVG/SUMC sa tokenami leksera stojacymi PRZED ID, wiec zaden strumien nie moze
// sie tak nazywac - reguly stream_factor przyjmuja wylacznie ID. Zastrzezenie jest
// dzialaniem gramatyki, nie osobna kontrola w kompilatorze, i ten test je przypina:
// gdyby ktos zdjal MIN z leksera albo dodal go do ID, `SUMC(x)` przestaloby byc
// jednoznaczne.
TEST(xparser, aggregate_keywords_are_reserved_stream_names) {
  for (const char *rql : {
           "DECLARE v INTEGER STREAM min, 1/500 FILE 'a.txt'",
           "DECLARE v INTEGER STREAM MAX, 1/500 FILE 'a.txt'",
           "DECLARE v INTEGER STREAM avg, 1/500 FILE 'a.txt'",
           "DECLARE v INTEGER STREAM SUMC, 1/500 FILE 'a.txt'",
       }) {
    const auto [parseResult, diagnostics] = parseCapturingStderr(rql);
    EXPECT_NE(parseResult, "OK") << rql;
    EXPECT_TRUE(parseResult.contains("expecting ID")) << rql << '\n' << parseResult;
    EXPECT_TRUE(diagnostics.contains("expecting ID")) << rql << '\n' << diagnostics;
  }
}

// Status parsowania jest stanem POJEDYNCZEGO wywolania, nie stanem procesu.
//
// Do 2026-09-05 "Fail" ladowalo w zmiennej plikowej `status`, ktorej parserRQLString nie
// zerowal na wejsciu. Bylo to nieszkodliwe wylacznie dlatego, ze exit(EPERM) wyprzedzal
// kazde nastepne wywolanie. Po zdjeciu exit() bez tego straznika pierwsze bledne zapytanie
// ad-hoc zatrulo by KAZDE nastepne w tym samym procesie serwera - takze poprawne.
//
// Drugie zapinane tu zalozenie nalezy do executorsm::getAdHoc: po bledzie skladni slowo
// kluczowe jest "UNRECOGNIZED", wiec kontrola statusu musi stac PRZED kontrola slowa.
TEST(xparser, parse_failure_does_not_poison_the_next_parse) {
  qTree rejected;
  testing::internal::CaptureStderr();
  auto [failed, failedKeyword, failedName] = parserRQLString(rejected, "ml");
  (void)testing::internal::GetCapturedStderr();
  ASSERT_NE(failed, "OK");
  EXPECT_TRUE(failed.contains("mismatched input 'ml'")) << failed;
  EXPECT_EQ(failedKeyword, "UNRECOGNIZED");

  qTree instance;
  auto [parseResult, keyword, name] = parserRQLString(instance, "DECLARE v INTEGER STREAM src, 1/500 FILE 'a.txt'");
  EXPECT_EQ(parseResult, "OK");
  EXPECT_EQ(keyword, "DECLARE");
  EXPECT_EQ(name, "src");
  EXPECT_TRUE(instance.exists("src"));
}

// Wartosc, ktorej plan nie moze przyjac, jest bledem PLANU zwracanym statusem parsowania, a nie
// FatalError-em ani abort(). Parser biegnie takze w procesie DZIALAJACEGO serwera - kanal ad-hoc
// i `xqry --reset` - wiec do 2026-09-25 kazdy z tych przypadkow konczyl cala instancje. Tutaj
// wywracal caly proces testu, zanim ktorakolwiek asercja zdazyla sie wykonac. Odpowiednik
// integracyjny: it_adhoc_parse_error (ad-hoc) i krok 3a it_service_reset (reset).
TEST(xparser, invalid_values_are_refused_without_killing_the_process) {
  struct Case {
    std::string rql;
    std::string reason;
  };
  const std::string source = "DECLARE a INTEGER STREAM core0, 1 FILE 'a.txt'\n";
  const std::vector<Case> cases{
      {"STORAGE ''", "directive STORAGE requires a non-empty value"},
      {"SUBSTRAT ''", "directive SUBSTRAT requires a non-empty value"},
      {"ROTATION ''", "directive ROTATION requires a non-empty value"},
      {"DECLARE a INTEGER STREAM core0, 1 FILE ''", "FILE of stream core0 requires a non-empty file name"},
      {source + "SELECT core0[0] STREAM dst FROM core0 FILE ''", "FILE of stream dst requires a non-empty file name"},
      {source + "SELECT core0[0] STREAM OUT_OF_BUSSINESS FROM core0", "OUT_OF_BUSSINESS is reserved stream name"},
      {"DECLARE a INTEGER STREAM OUT_OF_BUSSINESS, 1 FILE 'a.txt'", "OUT_OF_BUSSINESS is reserved stream name"},
      {"DECLARE a INTEGER STREAM core0, 1/0 FILE 'a.txt'", "fraction 1/0 has a zero denominator"},
      // Druga droga do tego samego ulamka: rational_se w wyrazeniu strumieniowym.
      {source + "SELECT * STREAM dst FROM core0 - 1/0", "fraction 1/0 has a zero denominator"},
      // Zerowy interwal w kazdej postaci rational_se i u kazdego odbiorcy (#308). DECLARE
      // przechodzil parser, `&`/`%`/`-` konczyly proces FatalError-em w kompilatorze.
      {"DECLARE a INTEGER STREAM core0, 0 FILE 'a.txt'", "interval 0 must be greater than zero"},
      {"DECLARE a INTEGER STREAM core0, 0.0 FILE 'a.txt'", "interval 0.0 must be greater than zero"},
      {"DECLARE a INTEGER STREAM core0, 0/5 FILE 'a.txt'", "interval 0/5 must be greater than zero"},
      {source + "SELECT core0[0] STREAM dst FROM core0 & 0", "interval 0 must be greater than zero"},
      {source + "SELECT core0[0] STREAM dst FROM core0 % 0", "interval 0 must be greater than zero"},
      {source + "SELECT core0[0] STREAM dst FROM core0 - 0", "interval 0 must be greater than zero"},
      // Wymiary spoza rational_se (#308, A2 C4 i M12). Krok 0 konczyl proces w kompilatorze,
      // okno 0 przy tworzeniu magazynu, pojemnosc 0 przy pierwszym zapisie; `RETENTION 0` i
      // `RETENTION 0 0` przechodzily bez zadnego skutku.
      {source + "SELECT * STREAM dst FROM core0@(0,2)", "AGSE step 0 must be greater than zero"},
      {source + "SELECT * STREAM dst FROM core0@(1,0)", "AGSE window 0 must be greater than zero"},
      {source + "SELECT * STREAM dst FROM core0@(1,-0)", "AGSE window 0 must be greater than zero"},
      {source + "SELECT core0[0] STREAM dst FROM core0 RETENTION 0 3", "RETENTION capacity 0 must be greater than zero"},
      {source + "SELECT core0[0] STREAM dst FROM core0 RETENTION 0 0", "RETENTION capacity 0 must be greater than zero"},
      {source + "SELECT core0[0] STREAM dst FROM core0 RETENTION 0", "RETENTION capacity 0 must be greater than zero"},
      // Dolna granica wymiarow z A2 M11. Generator, szerokosc okna rekordowego i `to_string(x:0)`
      // odrzucal dotad dopiero kompilator albo nie odrzucal nikt: `to_string(x:0)` dawalo po cichu
      // szerokosc domyslna, a `INTEGER[0]` - pole o zerowej dlugosci.
      {source + "SELECT core0[$] STREAM cell[0] FROM core0", "stream generator size 0 must be greater than zero"},
      {"DECLARE a INTEGER[0] STREAM core0, 1 FILE 'a.txt'", "field size 0 must be greater than zero"},
      {"DECLARE a STRING[0] STREAM core0, 1 FILE 'a.txt'", "field size 0 must be greater than zero"},
      {source + "SELECT to_string(core0[0]:0) STREAM dst FROM core0", "to_string width 0 must be greater than zero"},
      {source + "SELECT MIN(core0[0]:0) STREAM dst FROM core0", "record window width 0 must be greater than zero"},
  };
  for (const auto &[rql, reason] : cases) {
    const auto [parseResult, diagnostics] = parseCapturingStderr(rql);
    EXPECT_NE(parseResult, "OK") << rql;
    EXPECT_TRUE(parseResult.contains(reason)) << rql << '\n' << parseResult;
  }

  // Odrzucona dyrektywa nie trafia do planu. Lustro: poprawna trafia, a magazyn dostaje koncowy '/'.
  qTree refused;
  testing::internal::CaptureStderr();
  (void)parserRQLString(refused, "STORAGE ''");
  (void)testing::internal::GetCapturedStderr();
  EXPECT_FALSE(refused.exists(":STORAGE"));

  qTree accepted;
  auto [acceptedResult, acceptedKeyword, acceptedName] = parserRQLString(accepted, "STORAGE 'temp'");
  EXPECT_EQ(acceptedResult, "OK");
  ASSERT_TRUE(accepted.exists(":STORAGE"));
  EXPECT_EQ(accepted[":STORAGE"].filename, "temp/");
}

// Lustro kontroli zera z #308: zero i minus przechodza tam, gdzie cos znacza. Ujemna szerokosc
// okna jest legalna (kompilator bierze abs), segmenty 0 to "bez limitu segmentow", a
// `DUMP ... RETENTION 0` to jawnie zapisana wartosc domyslna "bez retencji".
TEST(xparser, zero_where_it_has_a_meaning_is_accepted) {
  qTree instance;
  auto [result, keyword, streamName] = parserRQLString(instance, R"(
        DECLARE a INTEGER STREAM core0, 1 FILE 'a.txt'
        SELECT * STREAM mirrored FROM core0@(1,-3)
        SELECT core0[0] STREAM unlimited FROM core0 RETENTION 3 0
        RULE r ON unlimited WHEN unlimited[0] > 0 DO DUMP -1 TO 1 RETENTION 0
      )");
  ASSERT_EQ(result, "OK");
  EXPECT_EQ(instance.getQuery("unlimited").retention.segments, 0U);
  EXPECT_EQ(instance.getQuery("unlimited").retention.capacity, 3U);
  ASSERT_EQ(instance.getQuery("unlimited").lRules.size(), 1U);
  EXPECT_EQ(instance.getQuery("unlimited").lRules.front().dump_retention, 0U);
}

namespace {

/// Sparsuj i skompiluj `rql`, zwracajac wynik compiler::compile().
///
/// Nazwa funkcji jest w gramatyce zwyklym ID, wiec bledna nazwa NIE jest bledem skladni
/// i nie konczy procesu - wychodzi lagodnie przez wartosc zwracana z compile(), tym samym
/// kanalem co pozostale kontrole planu. Dlatego te testy nie potrzebuja EXPECT_EXIT.
std::string compileRql(const std::string &rql, const std::optional<int> &historyBudgetMib = std::nullopt) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, rql);
  if (parseResult != "OK") return parseResult;
  compiler compilerInstance(instance);
  if (historyBudgetMib) compilerInstance.setHistoryMemoryBudget(*historyBudgetMib);
  return compilerInstance.compile();
}

/// Plany z ogonem rzedu 10^6..10^9 potrzebuja historii ponad domyslny budzet pamieci. Do 2026-11-23
/// miescily sie w nim tylko dlatego, ze pojemnosci liczone w rational<int> wychodzily zanizone (#637).
/// Testy ogona i zakresu pojemnosci sprawdzaja rachunek, nie budzet, wiec dostaja budzet najwiekszy.
constexpr int kLargestHistoryBudgetMib = std::numeric_limits<int>::max();

std::string selectRql(const std::string &selectList) {
  return "SUBSTRAT 'memory'\n"
         "DECLARE a INTEGER, b INTEGER STREAM src, 1 FILE 'src.txt'\n"
         "SELECT " +
         selectList + " STREAM out FROM src\n";
}

}  // namespace

// Wielkosc liter w nazwie funkcji przestala byc czescia skladni. Do 2026-08-29 gramatyka
// miala literaly 'Sqrt', 'Ceil', 'Floor', a ewaluator skladal nazwe do malych liter przed
// dopasowaniem - `Sqrt(x)` przechodzilo, `sqrt(x)` bylo bledem skladni, a dla `to_integer`
// i `isnull` bylo odwrotnie.
TEST(xparser, function_name_is_case_insensitive) {
  for (const char *call : {"Sqrt(a)", "sqrt(a)", "SQRT(a)", "SqRt(a)"}) {
    EXPECT_EQ(compileRql(selectRql(call)), "OK") << call;
  }
}

// Do tokena idzie postac KANONICZNA z rqlFunctions.hpp, a nie ta napisana przez autora.
// Trzyma to zrzuty planu stabilne - wzorce testow integracyjnych i zapisy planow pilota H9
// pokazuja `CALL(Sqrt)` niezaleznie od pisowni w zrodle. Bez kanonizacji porownania
// `getStr_() == "to_string"` w exitExpression i exprSimplify przestalyby dzialac.
TEST(xparser, function_name_is_canonicalized_in_token) {
  for (const char *call : {"sqrt(a)", "SQRT(a)"}) {
    qTree instance;
    auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, selectRql(call));
    ASSERT_EQ(parseResult, "OK") << call;

    bool found = false;
    for (const auto &q : instance)
      for (const auto &f : q.lSchema)
        for (const auto &tk : f.lProgram)
          if (tk.getCommandID() == CALL && tk.getStr_() == "Sqrt") found = true;
    EXPECT_TRUE(found) << call;
  }
}

// Skroty konwersji (2026-09-14 - zapis potoku EKG musial zmiescic sie w kolumnie artykulu):
// `int` = `to_integer`, `float` = `to_float`, `real` = `to_double`, `str` = `to_string`. Skrot zyje
// wylacznie w parserze: do tokena idzie postac kanoniczna, wiec ewaluator, typowanie i zrzuty planu
// go nie znaja. `str(a:8)` sprawdza, ze skrot przechodzi takze przez postac z szerokoscia (CALL2).
// `INT` (wielkimi) jest od 2026-12-05 tokenem typu, wiec skrotem funkcji jest tylko `int` i `Int`.
TEST(xparser, conversion_aliases_are_canonicalized_in_token) {
  const std::vector<std::tuple<std::string, command_id, std::string, rdb::descFld>> cases{
      {"int(a)", CALL, "to_integer", rdb::INTEGER},  {"Int(a)", CALL, "to_integer", rdb::INTEGER},
      {"float(a)", CALL, "to_float", rdb::FLOAT},    {"real(a)", CALL, "to_double", rdb::DOUBLE},
      {"str(a:8)", CALL2, "to_string", rdb::STRING},
  };
  for (const auto &[call, command, canonical, type] : cases) {
    qTree instance;
    auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, selectRql(call));
    ASSERT_EQ(parseResult, "OK") << call;

    bool found = false;
    for (const auto &q : instance)
      for (const auto &f : q.lSchema)
        for (const auto &tk : f.lProgram)
          if (tk.getCommandID() == command && tk.getStr_() == canonical) found = true;
    EXPECT_TRUE(found) << call;

    compiler compilerInstance(instance);
    ASSERT_EQ(compilerInstance.compile(), "OK") << call;
    EXPECT_EQ(instance.getQuery("out").lSchema.front().field_.rtype, type) << call;
  }
}

// Siedem funkcji bylo zaimplementowanych w ewaluatorze, ale nie stalo ich w gramatyce,
// wiec byly z RQL nieosiagalne. To odwrotna polowa tej samej rozbieznosci list.
TEST(xparser, implemented_functions_are_reachable_from_rql) {
  for (const char *call : {"round(a)", "trunc(a)", "sin(a)", "cos(a)", "tan(a)", "log(a)", "log2(a)"}) {
    EXPECT_EQ(compileRql(selectRql(call)), "OK") << call;
  }
}

// Funkcje dopisane po zamknieciu listy parsera. `Abs` liczy sie wprost na wariancie, zeby nie tracic
// dokladnosci wartosci wymiernej; `IsZero`/`IsNonZero` wnosza predykat do wyrazenia
// w SELECT, gdzie porownania z `term_logic` nie sa dostepne.
TEST(xparser, newly_implemented_functions_compile) {
  // `Length` doszedl 30.08.2026, po doprowadzeniu pola STRING do wyrazenia (pozycja 12).
  for (const char *call : {"Abs(a)", "abs(a)", "IsZero(a)", "isnonzero(a)", "Length(a)", "LENGTH(a)", "exp(a)", "EXP(a)"}) {
    EXPECT_EQ(compileRql(selectRql(call)), "OK") << call;
  }
}

// Sedno pozycji 1 z paper-arXiv/debs/done/requested.md: `-c` jest bramka. Te nazwy stały w gramatyce
// bez implementacji, wiec plan kompilowal sie czysto i ginal dopiero w wykonaniu na
// `Unsupported function call`. Teraz odpadaja na kompilacji, kanalem `Check result:`.
TEST(xparser, unknown_function_is_rejected_at_compile_time) {
  // covers: compiler.compiler.2~1
  for (const char *call : {"Crc(a)", "Sum(a)", "Sign(a)", "Chr(a)", "Count(a)", "IntCast(a)", "FloatCast(a)", "ToNumber(a)",
                           "ToTimeStamp(a)", "Sqrtt(a)"}) {
    const std::string result = compileRql(selectRql(call));
    EXPECT_NE(result, "OK") << call;
    EXPECT_NE(result.find("not a known RQL function"), std::string::npos) << call << " -> " << result;
  }
}

// Nieznana nazwa w warunku reguly musi odpasc tak samo jak w liscie SELECT: warunek jest
// osobnym programem tokenow i przebieg kontrolny musi go obejsc.
TEST(xparser, unknown_function_in_rule_condition_is_rejected) {
  const std::string result = compileRql(
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER, b INTEGER STREAM src, 1 FILE 'src.txt'\n"
      "SELECT a, b STREAM out FROM src\n"
      "RULE alarm ON out WHEN Crc(out[0]) >= 1 DO DUMP -1 TO 1 RETENTION 8\n");
  EXPECT_NE(result, "OK");
  EXPECT_NE(result.find("not a known RQL function"), std::string::npos) << result;
}

// Zadeklarowana szerokosc `f(expr : N)` nalezy wylacznie do `to_string` - N jest szerokoscia
// pola wyjsciowego, a nie wartoscia na stosie. Arnosc sprawdza tabela w rqlFunctions.hpp,
// a nie ksztalt gramatyki, wiec dodanie funkcji o innej arnosci nie wymaga regeneracji ANTLR.
TEST(xparser, declared_width_is_rejected_for_functions_without_width) {
  // covers: compiler.compiler.2~1
  const std::string result = compileRql(selectRql("Sqrt(a:8)"));
  EXPECT_NE(result, "OK");
  EXPECT_NE(result.find("takes no width argument"), std::string::npos) << result;

  EXPECT_EQ(compileRql(selectRql("to_string(a:8)")), "OK");
  EXPECT_EQ(compileRql(selectRql("TO_STRING(a:8)")), "OK");
}

namespace {

/// Plan z jedna szeroka klauzula FROM: `str01 + str02 + ... + strNN`.
///
/// Nazwa substratu rosnie LINIOWO z liczba skladnikow - kazdy poziom doklada
/// "STREAM_ADD_" (11), podkreslenie i piecioznakowa nazwe operandu, czyli 17 bajtow.
/// Dwa skladniki daja 22 bajty, wiec prog 200 wypada miedzy 12. a 13. skladnikiem.
std::string wideFromClause(int operandCount) {
  std::string clause("str01");
  for (int index = 2; index <= operandCount; ++index)
    clause += std::format("+str{:02}", index);
  return clause;
}

std::string wideAdditionPlan(int operandCount) {
  std::string rql("SUBSTRAT 'memory'\n");
  for (int index = 1; index <= operandCount; ++index)
    rql += std::format("DECLARE v INTEGER STREAM str{:02}, 1 FILE 'd{:02}.txt'\n", index, index);
  return rql + "SELECT * STREAM wide FROM " + wideFromClause(operandCount) + "\n";
}

/// Nazwa szczytowego substratu planu - pierwszego operandu programu zapytania `wide`.
///
/// To ten wezel niesie CALY lancuch skladnikow, wiec to on jako pierwszy uderza w NAME_MAX.
/// Ostatni STREAM_ADD zostaje w samym zapytaniu publicznym i substratu nie dostaje, wiec
/// szczyt lancucha ma o jeden skladnik mniej niz klauzula FROM.
std::string topSubstratName(qTree &plan) { return plan.getQuery("wide").lProgram.front().getStr_(); }

}  // namespace

// Ponizej progu nazwa ma zostac DOKLADNIE taka jak dotad. To przypina brak przemianowania:
// gałąź skrótu wolno wprowadzić tylko tam, gdzie nazwa czytelna i tak jest nie do zapisania,
// bo kazde przemianowanie unieważnia wzorce testow integracyjnych i artefakty na dysku.
TEST(xcompiler, substrate_name_stays_readable_below_threshold) {
  auto plan = compilePlan(wideAdditionPlan(12));

  const auto longest = topSubstratName(plan);
  EXPECT_EQ(longest,
            "STREAM_ADD_STREAM_ADD_STREAM_ADD_STREAM_ADD_STREAM_ADD_STREAM_ADD_STREAM_ADD_STREAM_ADD_STREAM_ADD_STREAM_ADD_"
            "str01_str02_str03_str04_str05_str06_str07_str08_str09_str10_str11");
  // Blisko progu, ale ponizej - inaczej test przestaje pilnowac granicy.
  EXPECT_GT(longest.size(), 150u);
  EXPECT_LE(longest.size(), 200u);
}

// Powyzej progu nazwa czytelna ustepuje skrotowi. Bez tego plan jest NIEZAPISYWALNY:
// nazwa substratu jest nazwa pliku, a NAME_MAX to 255 bajtow.
TEST(xcompiler, wide_from_clause_falls_back_to_digest) {
  // covers: compiler.compiler.5~1
  auto plan = compilePlan(wideAdditionPlan(14));

  bool sawDigest = false;
  for (auto &q : plan) {
    if (!q.isSubstrat) continue;
    EXPECT_LE(q.id.size(), 200u) << "nazwa substratu ponad progiem: " << q.id;
    EXPECT_TRUE(std::ranges::all_of(q.id, [](unsigned char c) { return std::isalnum(c) != 0 || c == '_'; }))
        << "nazwa substratu nie jest identyfikatorem: " << q.id;
    if (q.id.starts_with("STREAM_ADD_x")) {
      sawDigest = true;
      // Prefiks operatora zostaje czytelny; skrot to 16 znakow szesnastkowych.
      EXPECT_EQ(q.id.size(), std::string("STREAM_ADD_x").size() + 16);
      EXPECT_TRUE(std::ranges::all_of(q.id.substr(std::string("STREAM_ADD_x").size()), [](unsigned char c) {
        return std::isxdigit(c) != 0;
      })) << q.id;
    }
  }
  EXPECT_TRUE(sawDigest) << "prog nie zadzialal - zaden wezel nie dostal skrotu";
}

// Skrot liczy sie z CALEJ nazwy czytelnej, wiec pozostaje CZYSTA FUNKCJA trojki
// (operator, parametr, operandy). Na tym stoja dwa niezmienniki: deduplikacja substratow
// oraz odtwarzanie nazwy wezla przeplotu w factorMatchedHashTimeMoves(), ktore sklada ja
// od nowa z nazw zrodel i wyszukuje po niej istniejacy wezel.
TEST(xcompiler, digest_name_is_a_pure_function_of_the_readable_name) {
  auto digestNames = [](qTree &plan) {
    std::vector<std::string> names;
    for (auto &q : plan)
      if (q.isSubstrat && q.id.starts_with("STREAM_ADD_x")) names.push_back(q.id);
    std::ranges::sort(names);
    return names;
  };

  // Ta sama szeroka klauzula w dwoch zapytaniach - jeden wspolny wezel, nie dwa.
  auto shared            = compilePlan(wideAdditionPlan(14) + "SELECT * STREAM twin FROM " + wideFromClause(14) + "\n");
  const auto sharedNames = digestNames(shared);
  ASSERT_EQ(sharedNames.size(), 1u);

  // Powtorna kompilacja daje ten sam skrot - nie zalezy on od kolejnosci w planie,
  // od adresow ani od liczby konsumentow.
  auto again = compilePlan(wideAdditionPlan(14));
  EXPECT_EQ(digestNames(again), sharedNames);

  // Inna kolejnosc skladnikow to INNY program, wiec musi dac inna nazwe. Gdyby skrot
  // nie zalezal od operandow, oba plany uzylyby jednej nazwy dla dwoch roznych wezlow -
  // dokladnie ta cicha zla odpowiedz, ktorej pilnuje validateSubstratNameUniqueness().
  std::string reversedClause("str14");
  for (int index = 13; index >= 1; --index)
    reversedClause += std::format("+str{:02}", index);
  auto reversed = compilePlan(wideAdditionPlan(14) + "SELECT * STREAM mirror FROM " + reversedClause + "\n");
  for (const auto &name : digestNames(reversed))
    if (name != sharedNames.front()) return;
  FAIL() << "odwrocona klauzula nie dostala wlasnego skrotu";
}

// Reduktor nad wezlem o skroconej nazwie. Sam substrat okna dziedziczy dluga nazwe zrodla,
// wiec rowniez przechodzi w galaz skrotu - a plan ma nadal miec ksztalt "okno, potem suma".
TEST(xcompiler, reducer_over_a_digest_named_substrate_keeps_its_shape) {
  auto plan = compilePlan(wideAdditionPlan(14) + "SELECT * STREAM reduced FROM SUMC(wide@(1,3))\n");

  auto &reduced = plan.getQuery("reduced");
  ASSERT_EQ(reduced.lProgram.size(), 2u);
  EXPECT_EQ(reduced.lProgram.back().getCommandID(), STREAM_SUM);

  const auto windowName = reduced.lProgram.front().getStr_();
  EXPECT_TRUE(plan.exists(windowName)) << windowName;
  EXPECT_LE(windowName.size(), 200u);
  EXPECT_TRUE(plan.getQuery(windowName).isSubstrat);
}

// --- Issue 236: drabina priorytetow operatorow strumieniowych ---------------------
//
// Do 2026-08-29 szesc operatorow o jednej postaci - operator plus literal nad jednym
// strumieniem - bylo rozrzuconych na dwa pietra gramatyki: `@`, `&`, `%` i `.agg` wiazaly
// mocniej niz `#`, a `>` i `-` slabiej. Zaden z nich nie dawal sie lancuchowac, bo wszystkie
// zadaly `stream_factor`, a wywolanie reduktora stalo o pietro za wysoko, wiec `a#MAX(b)`
// bylo bledem skladni. RQL.g4 opisuje docelowa drabine; ponizsze testy przypinaja KAZDA
// jej granice od strony planu.
//
// Metoda jest wszedzie ta sama: zapis bez nawiasow ma dac DOKLADNIE ten plan, co zapis
// z nawiasami stawiajacymi grupowanie wprost. Nazwy substratow sa pochodna struktury
// wyrazenia, wiec rownosc ksztaltow planu jest rownowaznoscia grupowania.

namespace {

/// Plan jednego wyrazenia strumieniowego nad trzema zrodlami o rownym takcie.
qTree streamExpressionPlan(const std::string &fromClause) {
  return compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE v INTEGER STREAM a, 1/500 FILE 'a.txt'\n"
      "DECLARE w INTEGER STREAM b, 1/500 FILE 'b.txt'\n"
      "DECLARE x INTEGER STREAM c, 1/500 FILE 'c.txt'\n"
      "SELECT * STREAM t FROM " +
      fromClause + "\n");
}

/// Ksztalt planu: kazdy wezel niebedacy deklaracja jako "id=program", posortowany.
std::string planShape(qTree &plan) {
  std::vector<std::string> nodes;
  for (auto &q : plan)
    if (!q.isDeclaration() && !q.isCompilerDirective()) nodes.push_back(q.id + "=" + fromProgram(q));
  std::ranges::sort(nodes);
  std::string out;
  for (const auto &node : nodes)
    out += node + "\n";
  return out;
}

/// Zapis bez nawiasow grupuje tak samo, jak zapis z nawiasami.
void expectSameGrouping(const std::string &bare, const std::string &parenthesized) {
  auto lhs = streamExpressionPlan(bare);
  auto rhs = streamExpressionPlan(parenthesized);
  EXPECT_EQ(planShape(lhs), planShape(rhs)) << bare << "   vs   " << parenthesized;
}

}  // namespace

// Poziom 1. Wywolanie reduktora domykaja wlasne nawiasy, wiec jest PRYMITYWEM i stoi tam,
// gdzie nazwa strumienia - po obu stronach `#` i pod kazdym postfiksem. Nawias w
// `MIN(a)#(MAX(b))` byl dokladany wylacznie po to, zeby zejsc na poziom stream_factor.
TEST(xparser, function_call_is_a_primary) {
  expectSameGrouping("MIN(a)#MAX(b)", "(MIN(a))#(MAX(b))");
  expectSameGrouping("a#MAX(b)", "a#(MAX(b))");
  expectSameGrouping("SUMC(a)#SUMC(b)", "(SUMC(a))#(SUMC(b))");
  expectSameGrouping("MIN(a)@(1,4)", "(MIN(a))@(1,4)");
  expectSameGrouping("MIN(a)&2", "(MIN(a))&2");
}

// Granica 2|3 - JEDYNA zmiana znaczenia wzgledem stanu sprzed 2026-08-29. `>` i `-` sa
// postfiksami unarnymi tak samo jak `&` i `%`, wiec wiaza mocniej niz przeplot.
//
// Test musi pokazac ROZNICE, a nie tylko rownowaznosc: oba grupowania sa poprawne i daja
// rozne plany (rozny ogon), wiec sama zgodnosc z nawiasami niczego by nie rozstrzygnela.
TEST(xparser, shift_binds_tighter_than_hash) {
  expectSameGrouping("a#b>1", "a#(b>1)");
  expectSameGrouping("a#b-1/4", "a#(b-1/4)");

  auto tight = streamExpressionPlan("a#b>1");
  auto loose = streamExpressionPlan("(a#b)>1");
  EXPECT_NE(planShape(tight), planShape(loose));
  EXPECT_TRUE(tight.exists("STREAM_TIMEMOVE_1_b"));
  EXPECT_TRUE(loose.exists("STREAM_HASH_a_b"));

  // Dominujacy zapis korpusu traci nawiasy i ma znaczyc dokladnie to samo.
  expectSameGrouping("a>1#b>2", "(a>1)#(b>2)");
}

// Granica 3|4 wynika z typowania, nie z konwencji: `#` zada zgodnych schematow, `+` schemat
// poszerza, wiec `a#b+c` ma tylko jeden dobrze otypowany odczyt.
TEST(xparser, hash_binds_tighter_than_concatenation) {
  expectSameGrouping("a#b+c", "(a#b)+c");
  expectSameGrouping("a+b#c", "a+(b#c)");
}

// Lacznosc operatorow binarnych MUSI zostac lewostronna: compiler sklada nazwe substratu
// lewostronnie, a ta nazwa jest nazwa pliku na dysku. Zmiana lacznosci przemianowalaby
// kazdy istniejacy artefakt, wiec ten test broni zgodnosci wstecz, a nie samej skladni.
TEST(xparser, binary_stream_operators_are_left_associative) {
  expectSameGrouping("a#b#c", "(a#b)#c");
  expectSameGrouping("a+b+c", "(a+b)+c");

  auto plan = streamExpressionPlan("a#b#c");
  EXPECT_TRUE(plan.exists("STREAM_HASH_a_b")) << "przeplot nie jest lewostronny";
}

namespace {

/// Programy pol SELECT-a w postaci ONP, kazde pole OSOBNO - do porownan grupowania
/// w wyrazeniu skalarnym i do liczenia pol.
///
/// Sam PARSER, bez kompilacji: uproszczenia algebraiczne (R3) zwinelyby stale i zatarly
/// roznice, o ktore chodzi. Zrodlem jest jeden strumien o dwoch polach, wiec `v` i `w` sa
/// zwyklymi odwolaniami FieldID.
///
/// Do 2026-10-04 (#328) pomocnik sklejal tokeny WSZYSTKICH pol w jeden napis, wiec program
/// rozbity na dwa pola porownywal sie rowno z poprawnym programem jednego pola.
std::vector<std::string> selectFieldPrograms(const std::string &expression) {
  qTree instance;
  auto [parseResult, keyword, streamName] = parserRQLString(instance,
                                                            "DECLARE v INTEGER, w INTEGER STREAM a, 1/500 TEXTFILE 'a.txt'\n"
                                                            "SELECT " +
                                                                expression + " STREAM t FROM a\n");
  EXPECT_EQ(parseResult, "OK") << expression;

  std::vector<std::string> fields;
  for (auto &f : instance.getQuery("t").lSchema) {
    std::ostringstream out;
    for (auto &tk : f.lProgram)
      out << tk << ";";
    fields.push_back(out.str());
  }
  return fields;
}

/// Program JEDYNEGO pola - wyrazenie, ktore rozpadlo sie na kilka pol, jest bledem samo w sobie.
std::string selectFieldProgram(const std::string &expression) {
  const auto fields = selectFieldPrograms(expression);
  EXPECT_EQ(fields.size(), 1U) << expression;
  return fields.empty() ? std::string{} : fields.front();
}

}  // namespace

// `^` stoi PIERWSZE w regule `term`, wiec wiaze mocniej niz `*` i `/` - a te z kolei
// mocniej niz `+`. Test pokazuje ROZNICE, nie tylko rownowaznosc: `v*w^2` i `(v*w)^2` to
// dwa rozne wyrazenia i tylko pierwsze ma znaczyc to, co zapis bez nawiasow.
TEST(xparser, power_binds_tighter_than_multiplication) {
  EXPECT_EQ(selectFieldProgram("v*w^2"), selectFieldProgram("v*(w^2)"));
  EXPECT_NE(selectFieldProgram("v*w^2"), selectFieldProgram("(v*w)^2"));

  EXPECT_EQ(selectFieldProgram("v/w^2"), selectFieldProgram("v/(w^2)"));
  EXPECT_EQ(selectFieldProgram("v+w^2"), selectFieldProgram("v+(w^2)"));
}

// Jedyny prawostronnie laczny operator tej gramatyki. Wolno tak, bo drabina `term` buduje
// program ONP dla expressionEvaluator, a nie nazwe substratu - lewostronnosc jest wymogiem
// tylko po stronie stream_expression, gdzie nazwa wezla jest nazwa pliku na dysku.
TEST(xparser, power_is_right_associative) {
  EXPECT_EQ(selectFieldProgram("v^w^2"), selectFieldProgram("v^(w^2)"));
  EXPECT_NE(selectFieldProgram("v^w^2"), selectFieldProgram("(v^w)^2"));
}

// #441: `+` i `-` maja rowny priorytet i sa lewostronne, tak samo `*` i `/`. Do 2026-10-20
// byly osobnymi alternatywami, wiec `v-w+1` znaczylo `v-(w+1)`, a `v/w*2` - `v/(w*2)`.
// Program jest przypiety wprost, a roznica wobec dawnego grupowania sprawdzona osobno.
TEST(xparser, additive_and_multiplicative_operators_are_left_associative) {
  EXPECT_EQ(selectFieldProgram("v-w+1"), "PUSH_ID3(v);PUSH_ID3(w);SUBTRACT(0);PUSH_VAL(1);ADD(0);");
  EXPECT_EQ(selectFieldProgram("v/w*2"), "PUSH_ID3(v);PUSH_ID3(w);DIVIDE(0);PUSH_VAL(2);MULTIPLY(0);");
  EXPECT_NE(selectFieldProgram("v-w+1"), selectFieldProgram("v-(w+1)"));
  EXPECT_NE(selectFieldProgram("v/w*2"), selectFieldProgram("v/(w*2)"));

  EXPECT_EQ(selectFieldProgram("v-w-1+2"), selectFieldProgram("((v-w)-1)+2"));
  EXPECT_EQ(selectFieldProgram("v+w-1"), selectFieldProgram("(v+w)-1"));
  EXPECT_EQ(selectFieldProgram("v*w/2"), selectFieldProgram("(v*w)/2"));
  EXPECT_EQ(selectFieldProgram("v-w*2+1"), selectFieldProgram("(v-(w*2))+1"));
}

// Literal ujemny jest PRYMITYWEM tego samego pietra, a `unary_op_expression` siega po caly
// `term` - stad asymetria, ktorej dla `*` nie bylo widac, bo tam nie zmieniala wyniku.
// Test utrwala stan faktyczny: dla `^` zamiar zapisuje sie nawiasem. Program jest przypiety
// wprost, bo rownosc dwoch programow nie dowodzi, ze ktorykolwiek jest poprawny (#328).
TEST(xparser, power_and_unary_minus_group_differently_for_literals_and_fields) {
  EXPECT_EQ(selectFieldProgram("-2^2"), selectFieldProgram("(-2)^2"));
  EXPECT_EQ(selectFieldProgram("-v^2"), selectFieldProgram("-(v^2)"));
  EXPECT_EQ(selectFieldProgram("-v^2"), "PUSH_ID3(v);PUSH_VAL(2);POWER(0);NEGATE(0);");
}

// --- #328: operatory jednoargumentowe nad wyrazeniem ---------------------------------
//
// Do 2026-10-04 operand stal w `expression`, a kazde wyjscie z `expression` zamyka pole
// SELECT. `-v` dawalo wiec pole `v` i drugie, puste pole, a operator ginal; nad warunkiem
// RULE operand wypadal z warunku do schematu. Testy przypinaja ONP i liczbe pol osobno.

TEST(xparser, unary_operators_emit_one_field_with_the_operator) {
  EXPECT_EQ(selectFieldPrograms("-v"), std::vector<std::string>{"PUSH_ID3(v);NEGATE(0);"});
  EXPECT_EQ(selectFieldPrograms("+v"), std::vector<std::string>{"PUSH_ID3(v);"});
  EXPECT_EQ(selectFieldPrograms("~v"), std::vector<std::string>{"PUSH_ID3(v);BIT_NOT(0);"});
  EXPECT_EQ(selectFieldPrograms("-(v+1)"), std::vector<std::string>{"PUSH_ID3(v);PUSH_VAL(1);ADD(0);NEGATE(0);"});
  EXPECT_EQ(selectFieldPrograms("--v"), std::vector<std::string>{"PUSH_ID3(v);NEGATE(0);NEGATE(0);"});
  EXPECT_EQ(selectFieldPrograms("-~v"), std::vector<std::string>{"PUSH_ID3(v);BIT_NOT(0);NEGATE(0);"});
}

TEST(xparser, unary_operators_in_a_multi_field_list) {
  const std::vector<std::string> expected{"PUSH_ID3(v);PUSH_ID3(v);NEGATE(0);MULTIPLY(0);", "PUSH_ID3(w);BIT_NOT(0);",
                                          "PUSH_ID3(w);"};
  EXPECT_EQ(selectFieldPrograms("v * -v, ~w, +w"), expected);
}

// Operand wiaze jak literal ujemny wobec `+` i `-`: `-v+1` to `(-v)+1`, tak jak `-2+1` to
// `(-2)+1`. Do 2026-10-04 operand siegal po cale `expression`, wiec `-v+1` znaczylo `-(v+1)`.
TEST(xparser, unary_minus_binds_tighter_than_binary_plus_and_minus) {
  EXPECT_EQ(selectFieldProgram("-v+1"), "PUSH_ID3(v);NEGATE(0);PUSH_VAL(1);ADD(0);");
  EXPECT_EQ(selectFieldProgram("-v-w"), "PUSH_ID3(v);NEGATE(0);PUSH_ID3(w);SUBTRACT(0);");
  EXPECT_EQ(selectFieldProgram("~v+w"), "PUSH_ID3(v);BIT_NOT(0);PUSH_ID3(w);ADD(0);");
  EXPECT_EQ(selectFieldProgram("v+-w"), "PUSH_ID3(v);PUSH_ID3(w);NEGATE(0);ADD(0);");
  EXPECT_NE(selectFieldProgram("-v+1"), selectFieldProgram("-(v+1)"));
}

TEST(xparser, unary_minus_in_a_rule_condition_stays_in_the_condition) {
  qTree instance;
  auto [parseResult, keyword, streamName] = parserRQLString(instance, R"(
      DECLARE v INTEGER STREAM a, 1 TEXTFILE 'a.txt'
      SELECT v STREAM t FROM a
      RULE r ON t WHEN -t[0] < 0 DO DUMP -1 TO 1
    )");
  ASSERT_EQ(parseResult, "OK");

  const auto &q = instance.getQuery("t");
  EXPECT_EQ(q.lSchema.size(), 1U) << "operand warunku wyciekl do schematu";
  ASSERT_EQ(q.lRules.size(), 1U);
  std::ostringstream out;
  for (const auto &tk : q.lRules.front().condition)
    out << tk << ";";
  EXPECT_EQ(out.str(), "PUSH_ID2(t[0]);NEGATE(0);PUSH_VAL(0);CMP_LT(0);");
}

// #441: porownanie ma najwyzej dwa operandy. Do 2026-10-20 lancuch przechodzil i liczyl sie
// cicho - `0 < t[0] < 10` jako `(0 < t[0]) < 10`, czyli zawsze 1. Odmowa wskazuje DRUGI
// operator, a zakres zapisany przez AND daje dwa porownania i jedno AND.
TEST(xparser, comparison_chain_in_rule_condition_is_a_syntax_error) {
  const std::string plan = "DECLARE v INTEGER STREAM a, 1 TEXTFILE 'a.txt'\nSELECT v STREAM t FROM a\nRULE r ON t WHEN ";
  for (const auto &[condition, second] : {std::pair<std::string, std::string>{"0 < t[0] < 10", "<"},
                                          {"0 <= t[0] < 10", "<"},
                                          {"t[0] = 1 = 1", "="},
                                          {"t[0] > 1 != 0", "!="},
                                          {"t[0] >= 0 AND 1 <= t[0] <= 9", "<="}}) {
    qTree instance;
    testing::internal::CaptureStderr();
    auto [parseResult, keyword, streamName] = parserRQLString(instance, plan + condition + " DO DUMP -1 TO 1\n");
    testing::internal::GetCapturedStderr();
    EXPECT_NE(parseResult, "OK") << condition;
    EXPECT_TRUE(parseResult.contains("'" + second + "'")) << condition << ": " << parseResult;
  }

  qTree instance;
  auto [parseResult, keyword, streamName] = parserRQLString(instance, plan + "0 < t[0] AND t[0] < 10 DO DUMP -1 TO 1\n");
  ASSERT_EQ(parseResult, "OK");
  std::ostringstream out;
  for (const auto &tk : instance.getQuery("t").lRules.front().condition)
    out << tk << ";";
  EXPECT_EQ(out.str(), "PUSH_VAL(0);PUSH_ID2(t[0]);CMP_LT(0);PUSH_ID2(t[0]);PUSH_VAL(10);CMP_LT(0);AND(0);");
}

// #441: `NOT` neguje cale porownanie i wiaze mocniej niz AND i OR, jak w SQL. Do 2026-10-20
// stal w `term`, wiec `NOT t[0] < 0` znaczylo `(NOT t[0]) < 0` - regula, ktora nigdy nie
// zadziala. Poza warunkiem RULE `NOT` jest bledem skladni.
TEST(xparser, not_negates_the_whole_comparison) {
  const std::string plan = "DECLARE v INTEGER STREAM a, 1 TEXTFILE 'a.txt'\nSELECT v STREAM t FROM a\nRULE r ON t WHEN ";
  for (const auto &[condition, expected] :
       {std::pair<std::string, std::string>{"NOT t[0] < 0", "PUSH_ID2(t[0]);PUSH_VAL(0);CMP_LT(0);NOT(0);"},
        {"NOT t[0] < 0 AND t[0] > 5",
         "PUSH_ID2(t[0]);PUSH_VAL(0);CMP_LT(0);NOT(0);PUSH_ID2(t[0]);PUSH_VAL(5);CMP_GT(0);AND(0);"},
        {"t[0] > 1 AND NOT t[0] = 5",
         "PUSH_ID2(t[0]);PUSH_VAL(1);CMP_GT(0);PUSH_ID2(t[0]);PUSH_VAL(5);CMP_EQUAL(0);NOT(0);AND(0);"},
        {"NOT t[0] = 1 OR t[0] = 3",
         "PUSH_ID2(t[0]);PUSH_VAL(1);CMP_EQUAL(0);NOT(0);PUSH_ID2(t[0]);PUSH_VAL(3);CMP_EQUAL(0);OR(0);"},
        {"NOT t[0] + 1 = 0", "PUSH_ID2(t[0]);PUSH_VAL(1);ADD(0);PUSH_VAL(0);CMP_EQUAL(0);NOT(0);"},
        {"NOT NOT t[0]", "PUSH_ID2(t[0]);NOT(0);NOT(0);"}}) {
    qTree instance;
    auto [parseResult, keyword, streamName] = parserRQLString(instance, plan + condition + " DO DUMP -1 TO 1\n");
    ASSERT_EQ(parseResult, "OK") << condition;
    std::ostringstream out;
    for (const auto &tk : instance.getQuery("t").lRules.front().condition)
      out << tk << ";";
    EXPECT_EQ(out.str(), expected) << condition;
  }

  for (const std::string &rejected : {"DECLARE v INTEGER STREAM a, 1 TEXTFILE 'a.txt'\nSELECT NOT v STREAM t FROM a\n",
                                      "DECLARE v INTEGER STREAM a, 1 TEXTFILE 'a.txt'\nSELECT v STREAM t FROM a\nRULE r ON t "
                                      "WHEN t[0] + NOT t[0] DO DUMP -1 TO 1\n"}) {
    qTree instance;
    testing::internal::CaptureStderr();
    auto [parseResult, keyword, streamName] = parserRQLString(instance, rejected);
    testing::internal::GetCapturedStderr();
    EXPECT_TRUE(parseResult.contains("'NOT'")) << rejected << ": " << parseResult;
  }
}

namespace {

/// Kompilacja planu z jednym zrodlem `src` typu `type` i jednym wyrazeniem `expression`
/// w SELECT albo w warunku RULE. RATIONAL nie ma deklaracji - daje go dopiero reduktor AVG.
std::string compileUnaryPlan(const std::string &type, const std::string &expression, bool inRule,
                             rdb::descFld *fieldType = nullptr) {
  const bool rational        = type == "RATIONAL";
  const std::string declared = rational ? "INTEGER" : type;
  const std::string from     = rational ? "AVG(src)" : "src";
  const std::string text =
      "DECLARE a " + declared + " STREAM src, 1 TEXTFILE 'src.txt'\n" + "SELECT * STREAM m FROM " + from + "\n" +
      (inRule ? "RULE r ON m WHEN " + expression + " > 0 DO DUMP -1 TO 1\n" : "SELECT " + expression + " STREAM o FROM m\n");
  qTree plan;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(plan, text);
  if (parseResult != "OK") return "parse: " + parseResult;
  compiler instance(plan);
  const auto result = instance.compile();
  if (result == "OK" && fieldType != nullptr) *fieldType = plan.getQuery("o").lSchema.front().field_.rtype;
  return result;
}

}  // namespace

// Decyzja wlasciciela (#328): `~` tylko dla BYTE i UINT, gdzie rowna sie `-a`; kazdy inny typ
// to odmowa planu, w SELECT i w warunku RULE (osobny przebieg checkRuleConditionShapes).
TEST(xcompiler, bitwise_not_is_refused_outside_byte_and_uint) {
  for (const char *type : {"INTEGER", "RATIONAL", "FLOAT", "DOUBLE", "STRING[4]"}) {
    for (const bool inRule : {false, true}) {
      const auto result = compileUnaryPlan(type, "~m[0]", inRule);
      EXPECT_NE(result.find("unary '~' is defined only for BYTE and UINT"), std::string::npos)
          << type << (inRule ? " (RULE)" : " (SELECT)") << ": " << result;
      if (inRule) EXPECT_NE(result.find("rule condition"), std::string::npos) << type << ": " << result;
    }
  }
}

// `-` nad napisem bylby wyjatkiem w slocie, a ten konczy serwer - stad odmowa juz w kompilacji.
TEST(xcompiler, unary_minus_over_string_is_refused) {
  for (const bool inRule : {false, true}) {
    const auto result = compileUnaryPlan("STRING[4]", "-m[0]", inRule);
    EXPECT_NE(result.find("unary '-' is not defined for STRING"), std::string::npos) << result;
  }
}

// Kontrola pozytywna: dozwolone pary przechodza i zachowuja typ operandu - `neg()` i `~` nie
// promuja. `+` jest tozsamoscia i przechodzi dla kazdego typu, takze napisu.
TEST(xcompiler, unary_operators_keep_the_operand_type) {
  const std::vector<std::tuple<std::string, std::string, rdb::descFld>> cases{
      {"BYTE", "~m[0]", rdb::BYTE},           {"UINT", "~m[0]", rdb::UINT},       {"BYTE", "-m[0]", rdb::BYTE},
      {"UINT", "-m[0]", rdb::UINT},           {"INTEGER", "-m[0]", rdb::INTEGER}, {"RATIONAL", "-m[0]", rdb::RATIONAL},
      {"FLOAT", "-m[0]", rdb::FLOAT},         {"DOUBLE", "-m[0]", rdb::DOUBLE},   {"STRING[4]", "+m[0]", rdb::STRING},
      {"INTEGER", "-(m[0]+1)", rdb::INTEGER},
  };
  for (const auto &[type, expression, expected] : cases) {
    rdb::descFld fieldType = rdb::NULLTYPE;
    ASSERT_EQ(compileUnaryPlan(type, expression, false, &fieldType), "OK") << type << " " << expression;
    EXPECT_EQ(fieldType, expected) << type << " " << expression;
    EXPECT_EQ(compileUnaryPlan(type, expression, true), "OK") << type << " " << expression << " (RULE)";
  }
}

// Poziom 2 jest lancuchowalny. Do 2026-08-29 kazdy z tych zapisow byl bledem skladni,
// bo postfiksy zadaly `stream_factor`, czyli nazwy albo nawiasu.
TEST(xparser, postfix_stream_operators_chain) {
  expectSameGrouping("a>1>2", "(a>1)>2");
  expectSameGrouping("a&2&2", "(a&2)&2");
  expectSameGrouping("a@(1,4)&2", "(a@(1,4))&2");
  // `-` przetaktowuje do ZADANEGO interwalu, wiec ogniwa lancucha musza isc od szybszego
  // do wolniejszego - inaczej plan pada na wiezie SUBTRACT, a nie na skladni.
  expectSameGrouping("a-1/4-1/2", "(a-1/4)-1/2");
  expectSameGrouping("a@(1,4).sumc", "(a@(1,4)).sumc");
}

// --- Issue 236: `#` przestaje kolidowac z komentarzem ----------------------------
//
// Lekser mial regule `'# ' ~[\r\n]*`, wiec o znaczeniu `#` decydowala SPACJA po nim.
// Skutek nie byl bledem, tylko cisza: `FROM a # b` kompilowalo sie jako `FROM a`, gubiac
// drugi operand bez zadnego komunikatu. Komentarz `#` obsluguje dzis wylacznie
// readLogicalLines() i zajmuje caly wiersz; w lekserze `#` znaczy zawsze przeplot.

// Odstep wokol `#` nie moze zmieniac planu. TRYBEM PORAZKI JEST CICHA ZLA ODPOWIEDZ:
// przed naprawa lewa strona dawala plan jednooperandowy i przechodzila kompilacje.
TEST(xparser, hash_operator_is_not_whitespace_sensitive) {
  expectSameGrouping("a # b", "a#b");
  expectSameGrouping("a # b > 1", "a#(b>1)");

  auto plan = streamExpressionPlan("a # b");
  EXPECT_EQ(fromProgram(plan.getQuery("t")), "PUSH_STREAM(a);PUSH_STREAM(b);STREAM_HASH(0);");
}

// Komentarz na koncu wiersza po `#` ma byc odrzucony GLOSNO. Tresc komentarza jest tu
// wielowyrazowa, wiec konczy sie bledem skladni; komentarz jednowyrazowy trafia dalej jako
// nazwa strumienia i ginie na nierozwiazanym odwolaniu - takze glosno. Komentarz konczacy
// wiersz zapisuje sie `//`.
TEST(xparser, trailing_hash_comment_is_rejected) {
  const auto [parseResult, diagnostics] = parseCapturingStderr("SELECT * STREAM t FROM a # komentarz na koncu wiersza");
  EXPECT_NE(parseResult, "OK");
  EXPECT_TRUE(parseResult.contains("extraneous input")) << parseResult;
  EXPECT_TRUE(diagnostics.contains("extraneous input")) << diagnostics;
}

// Komentarz zajmujacy caly wiersz - takze wciety - nadal jest komentarzem. Przechodzi
// przez readLogicalLines(), a nie przez lekser, wiec wymaga sciezki plikowej.
TEST(xparser, whole_line_hash_comment_survives) {
  const std::string fileName("ut_hash_comment.rql");
  {
    std::ofstream out(fileName);
    out << "# komentarz pelnowierszowy\n"
        << "   # komentarz wciety\n"
        << "SUBSTRAT 'memory'\n"
        << "DECLARE v INTEGER STREAM a, 1/500 FILE 'a.txt'\n"
        << "DECLARE w INTEGER STREAM b, 1/500 FILE 'b.txt'\n"
        << "SELECT * STREAM t FROM a # b\n";
  }

  qTree instance;
  ASSERT_EQ(parserRQLFile_4Test(instance, fileName), "OK");
  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  // Komentarze zniknely, a `#` w klauzuli FROM zostal przeplotem.
  EXPECT_EQ(fromProgram(instance.getQuery("t")), "PUSH_STREAM(a);PUSH_STREAM(b);STREAM_HASH(0);");
}

// Numer wiersza w komunikacie o bledzie skladni jest numerem wiersza PLIKU.
//
// Parser dostaje pojedyncza instrukcje wyjeta przez readLogicalLines, wiec sam liczy od
// jedynki: bez przekazanej kotwicy kazda odmowa wskazywala wiersz 1, takze dla bledu w
// polowie duzego planu - a operator dostawal pozycje, ktorej w pliku nie da sie odnalezc.
// Kotwica jest PIERWSZYM wierszem instrukcji, bo kontynuacje `\\` sa sklejane w jeden
// wiersz logiczny i pozycja wewnatrz sklejki w pliku nie istnieje.
TEST(xparser, syntax_error_reports_the_line_of_the_file) {
  const std::string fileName("ut_error_line.rql");
  {
    std::ofstream out(fileName);
    out << "# komentarz pelnowierszowy\n"
        << "SUBSTRAT 'memory'\n"
        << "\n"
        << "DECLARE v INTEGER STREAM a, 1/500 FILE 'a.txt'\n"
        << "SELECT ((( STREAM t FROM a\n";
  }

  qTree instance;
  testing::internal::CaptureStderr();
  const std::string status      = parserRQLFile_4Test(instance, fileName);
  const std::string diagnostics = testing::internal::GetCapturedStderr();
  // Wiersz pusty i wiersz komentarza nie trafiaja do parsera, ale LICZA sie do numeracji.
  EXPECT_TRUE(status.contains("line 5:")) << status;
  EXPECT_TRUE(diagnostics.contains("line:5:")) << diagnostics;

  const std::string continuedFileName("ut_error_line_continued.rql");
  {
    std::ofstream out(continuedFileName);
    out << "SUBSTRAT 'memory'\n"
        << "DECLARE v INTEGER STREAM a, \\\n"
        << "        1/500 FILE 'a.txt'\n"
        << "SELECT ((( STREAM t \\\n"
        << "        FROM a\n";
  }

  qTree continued;
  testing::internal::CaptureStderr();
  const std::string continuedStatus = parserRQLFile_4Test(continued, continuedFileName);
  (void)testing::internal::GetCapturedStderr();
  // Bledna instrukcja zaczyna sie w wierszu 4 i jest sklejona z wierszem 5.
  EXPECT_TRUE(continuedStatus.contains("line 4:")) << continuedStatus;
}

// ---------------------------------------------------------------------------------------
// Generator strumieni: `SELECT cells[$] STREAM cell[24] FROM cells`
// ---------------------------------------------------------------------------------------

namespace {

/// Plan w postaci porownywalnej: strumienie posortowane po nazwie, kazdy z pelna trescia.
///
/// Poza operatorem query::operator<< (id, plik, interwal, schemat, program) doklada ogon
/// i poczatek logiczny, bo to one niosa skutki czasowe planu - a wlasnie o brak roznicy
/// w skutkach chodzi w tescie rownowaznosci.
std::string renderPlan(qTree &plan) {
  std::vector<std::string> rendered;
  rendered.reserve(plan.size());
  for (auto &q : plan) {
    std::ostringstream os;
    os << q << ",tail:" << q.startupLatency << ",origin:" << q.logicalOrigin;
    rendered.push_back(os.str());
  }
  std::ranges::sort(rendered);
  std::string out;
  for (const auto &entry : rendered)
    out += entry + "\n";
  return out;
}

}  // namespace

/// Wlasciwosc, dla ktorej generator zostal zrobiony tak, a nie inaczej: po ekspansji plan
/// jest NIE DO ODROZNIENIA od recznie rozpisanych SELECT-ow. Gdyby ten test zaczal padac,
/// generator przestalby byc skrotem zapisu, a stalby sie osobnym bytem w silniku.
TEST(xcompiler, generator_plan_is_identical_to_hand_written_plan) {
  // covers: compiler.compiler.4~1
  qTree generated;
  auto [genParse, genKeyword, genName] = parserRQLString(generated, R"(
        DECLARE cell INTEGER[4] STREAM cells, 1/10 FILE 'cells.txt'
        SELECT cells[$] STREAM cell[4] FROM cells
        SELECT * STREAM grp FROM cell[0]#cell[1]#cell[2]#cell[3]
      )");
  ASSERT_EQ(genParse, "OK");
  compiler generatedCompiler(generated);
  ASSERT_EQ(generatedCompiler.compile(), "OK");

  qTree handWritten;
  auto [manParse, manKeyword, manName] = parserRQLString(handWritten, R"(
        DECLARE cell INTEGER[4] STREAM cells, 1/10 FILE 'cells.txt'
        SELECT cells[0] STREAM cell$0 FROM cells
        SELECT cells[1] STREAM cell$1 FROM cells
        SELECT cells[2] STREAM cell$2 FROM cells
        SELECT cells[3] STREAM cell$3 FROM cells
        SELECT * STREAM grp FROM cell$0#cell$1#cell$2#cell$3
      )");
  ASSERT_EQ(manParse, "OK");
  compiler handWrittenCompiler(handWritten);
  ASSERT_EQ(handWrittenCompiler.compile(), "OK");

  EXPECT_EQ(renderPlan(generated), renderPlan(handWritten));
}

/// `$` poza nawiasami kwadratowymi jest WARTOSCIA, wiec kazda instancja liczy co innego.
TEST(xcompiler, generator_substitutes_ordinal_as_a_value) {
  // covers: compiler.compiler.4~1
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        DECLARE cell INTEGER[4] STREAM cells, 1/10 FILE 'cells.txt'
        SELECT cells[0]+$ STREAM cell[3] FROM cells
      )");
  ASSERT_EQ(parseResult, "OK");
  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  // Po ekspansji nie ma juz sladu po PUSH_GENIDX w calym planie.
  for (const auto &qry : instance)
    for (const auto &f : qry.lSchema)
      EXPECT_EQ(std::ranges::count_if(f.lProgram, [](const token &t) { return t.getCommandID() == PUSH_GENIDX; }), 0) << qry.id;

  // Wartosci nie sprawdzamy tokenem, tylko rownowaznoscia planow: dla instancji zerowej
  // `cells[0]+0` zwija simplifyFieldExpressions() i PUSH_VAL(0) prawidlowo znika. Porownanie
  // z recznym zapisem jest odporne na przebiegi upraszczajace, bo dotykaja obu planow tak samo.
  qTree handWritten;
  auto [manParse, manKeyword, manName] = parserRQLString(handWritten, R"(
        DECLARE cell INTEGER[4] STREAM cells, 1/10 FILE 'cells.txt'
        SELECT cells[0]+0 STREAM cell$0 FROM cells
        SELECT cells[0]+1 STREAM cell$1 FROM cells
        SELECT cells[0]+2 STREAM cell$2 FROM cells
      )");
  ASSERT_EQ(manParse, "OK");
  compiler handWrittenCompiler(handWritten);
  ASSERT_EQ(handWrittenCompiler.compile(), "OK");

  EXPECT_EQ(renderPlan(instance), renderPlan(handWritten));
}

/// `$` w klauzuli FROM buduje kaskade rodzin: okno per instancja poprzedniej rodziny.
TEST(xcompiler, generator_expands_ordinal_in_from_clause) {
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, R"(
        DECLARE cell INTEGER[4] STREAM cells, 1/10 FILE 'cells.txt'
        SELECT cells[$] STREAM cell[4] FROM cells
        SELECT * STREAM w[4] FROM cell[$]@(2,4)
      )");
  ASSERT_EQ(parseResult, "OK");
  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  for (int ordinal = 0; ordinal < 4; ++ordinal) {
    EXPECT_TRUE(instance.exists("cell$" + std::to_string(ordinal)));
    EXPECT_TRUE(instance.exists("w$" + std::to_string(ordinal)));
  }
  // Odwolanie `cell[3]` zostalo nazwa fizyczna, a nie zapisem z nawiasem.
  EXPECT_EQ(std::ranges::count_if(instance, [](const query &qry) { return qry.id.find('[') != std::string::npos; }), 0);
}

/// Generator bez `$` wyprodukowalby N identycznych strumieni pod roznymi nazwami - to zawsze
/// pomylka zapisu, nigdy zamiar, wiec kompilator ma ja zatrzymac.
TEST(xcompiler, rejects_generator_without_ordinal) {
  // covers: compiler.compiler.3~1
  const std::string verdict = compileRql(R"(
        DECLARE cell INTEGER[4] STREAM cells, 1/10 FILE 'cells.txt'
        SELECT cells[0] STREAM cell[4] FROM cells
      )");
  EXPECT_NE(verdict, "OK");
  EXPECT_NE(verdict.find("uses no '$'"), std::string::npos) << verdict;
}

/// `[0]` musi byc odrozniane od braku generatora - inaczej stalby sie po cichu strumieniem `cell`.
TEST(xcompiler, rejects_zero_sized_generator) {
  // covers: compiler.compiler.3~1
  const std::string verdict = compileRql(R"(
        DECLARE cell INTEGER[4] STREAM cells, 1/10 FILE 'cells.txt'
        SELECT cells[$] STREAM cell[0] FROM cells
      )");
  EXPECT_NE(verdict, "OK");
  EXPECT_NE(verdict.find("stream generator size 0 must be greater than zero"), std::string::npos) << verdict;
}

// Skladnia gen_index gwarantuje ksztalt przed wejsciem do genIndexFolder. Brak
// argumentu, obcy operator i niedomkniety nawias nie docieraja do jego K1 (#474).
TEST(xparser, malformed_generator_indices_are_refused_before_compilation) {
  for (const char *index : {"$+", "$/2", "($+1", "$+)", "*2"}) {
    qTree plan;
    testing::internal::CaptureStderr();
    const auto result = parsePlanText(plan,
                                      "DECLARE v INTEGER[4] STREAM src, 1 BINFILE 'src.bin'\n"
                                      "SELECT src[" +
                                          std::string(index) + "] STREAM cell[2] FROM src\n");
    testing::internal::GetCapturedStderr();
    EXPECT_NE(result.status, "OK") << index;
  }
}

// --- wymiary zlozone, znane dopiero po przebiegach kompilatora (A2 M11) -----------------------

// Generator to jedyny zapis, w ktorym jedna linia RQL daje wiele strumieni - kopie zapytania na
// kazda instancje. Planu wiekszego niz slot magistrali serwer i tak nie uruchomi, wiec odmowa zapada
// PRZED kopiowaniem. Plan bez generatora zostaje magistrali (it_service_reset_race).
TEST(xcompiler, stream_count_after_generator_expansion_is_limited) {
  // covers: compiler.compiler.4~1
  const std::string source = "DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'\n";
  EXPECT_EQ(compileRql(source + "SELECT src[0]+$ STREAM cell[147] FROM src\n"), "OK");

  const std::string verdict = compileRql(source + "SELECT src[0]+$ STREAM cell[148] FROM src\n");
  EXPECT_TRUE(verdict.contains("Plan has 149 streams after expanding stream generators; the limit is 148")) << verdict;
  EXPECT_TRUE(verdict.contains("stream generator 'cell' adds 148")) << verdict;
}

namespace {
/// `SELECT to_string(src[0]:65536), ... STREAM wide FROM src` z `count` polami - kazde po 64 KiB.
std::string wideStringSelect(int count) {
  std::string list;
  for (int i = 0; i < count; ++i)
    list += std::string(i == 0 ? "" : ", ") + "to_string(src[0]:65536)";
  return "SELECT " + list + " STREAM wide FROM src\n";
}
}  // namespace

// Rekord do 1 MiB, pole do 65536 elementow. Kontrola liczy z lSchema w int64, zanim ktorykolwiek
// przebieg zbuduje rdb::Descriptor - to jego budowa (offsety w int, mapowanie na element) i payload
// sa tym, przed czym ma zdazyc.
TEST(xcompiler, record_size_is_limited) {
  const std::string source = "DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'\n";
  // Ksztalt znany juz z parsera: 16 x 64 KiB to dokladnie 1 MiB.
  EXPECT_EQ(compileRql(source + wideStringSelect(16)), "OK");
  std::string verdict = compileRql(source + wideStringSelect(17));
  EXPECT_TRUE(verdict.contains("Stream 'wide' needs a record of 1114112 bytes; the limit is 1048576")) << verdict;

  // Okno AGSE ma |window| slotow o szerokosci NAJSZERSZEGO elementu zrodla, wiec nad napisem rosnie
  // z iloczynem. Pierwszy odpowiada rekord WEJSCIOWY (payload, ktory streamInstance alokuje z
  // descriptorFrom), bo sprawdzany jest, zanim ktorykolwiek przebieg go zbuduje.
  const std::string text = "DECLARE s STRING[65536] STREAM txt, 1 FILE 't.txt'\n";
  EXPECT_EQ(compileRql(text + "SELECT * STREAM w FROM txt@(1,16)\n"), "OK");
  verdict = compileRql(text + "SELECT * STREAM w FROM txt@(1,17)\n");
  EXPECT_TRUE(verdict.contains("Stream 'w' reads an input record of 1114112 bytes; the limit is 1048576")) << verdict;
  // Jedno pole wyjscia, 4 GiB wejscia - dawniej przepelnienie int w offsetach deskryptora wejsciowego.
  verdict = compileRql(text + "SELECT txt[0] STREAM w FROM txt@(1,65536)\n");
  EXPECT_TRUE(verdict.contains("Stream 'w' reads an input record of 4294967296 bytes; the limit is 1048576")) << verdict;

  // Wejscie rosnie dopiero w inferFieldShapes(): pole `a` staje sie napisem 60000 znakow, gdy przebieg
  // pozna typ zrodla, a okno nad nim bylo wczesniej oknem nad INTEGER.
  verdict = compileRql(
      "DECLARE s STRING[30000] STREAM txt, 1 FILE 't.txt'\n"
      "SELECT txt[0]+txt[0] STREAM a FROM txt\n"
      "SELECT a[0] STREAM w FROM a@(1,65536)\n");
  EXPECT_TRUE(verdict.contains("Stream 'w' reads an input record of 3932160000 bytes; the limit is 1048576")) << verdict;

  // Suma strumieni skleja rekordy obu skladnikow - kazdy z nich miesci sie w granicy.
  std::string nine;
  for (int i = 0; i < 9; ++i)
    nine += std::string(i == 0 ? "" : ", ") + "s" + std::to_string(i) + " STRING[65536]";
  verdict = compileRql("DECLARE " + nine + " STREAM a, 1 FILE 'a.txt'\nDECLARE " + nine +
                       " STREAM b, 1 FILE 'b.txt'\nSELECT * STREAM w FROM a+b\n");
  EXPECT_TRUE(verdict.contains("Stream 'w' reads an input record of 1179648 bytes; the limit is 1048576")) << verdict;
}

// Przeplot czyta w takcie rekord JEDNEGO skladnika, ale slot wejscia ma na kazdej pozycji dluzszy
// z dwoch elementow. Uklady lustrzane - 10 napisow po 64 KiB i 10 bajtow wobec 10 bajtow i 10 napisow -
// mieszcza sie w granicy kazdy z osobna (655370 B), a rekord wejsciowy ma same napisy (1310720 B).
// Do 2026-09-27 checkInputRecord pomijal `#`.
TEST(xcompiler, hash_input_record_is_limited) {
  std::string strings;
  std::string bytes;
  for (int i = 0; i < 10; ++i) {
    strings += ", s" + std::to_string(i) + " STRING[65536]";
    bytes += ", b" + std::to_string(i) + " BYTE";
  }
  auto declare = [](const std::string &fields, const std::string &name) {
    return "DECLARE " + fields.substr(2) + " STREAM " + name + ", 1 FILE '" + name + ".txt'\n";
  };
  const std::string verdict =
      compileRql(declare(strings + bytes, "a") + declare(bytes + strings, "b") + "SELECT * STREAM w FROM a#b\n");
  EXPECT_TRUE(verdict.contains("Stream 'w' reads an input record of 1310720 bytes; the limit is 1048576")) << verdict;

  // Ten sam uklad po obu stronach: slot wejscia rowny slotowi zrodla.
  EXPECT_EQ(compileRql(declare(strings + bytes, "a") + declare(strings + bytes, "b") + "SELECT * STREAM w FROM a#b\n"), "OK");
}

// Schemat wyjscia przeplotu ma ten sam ksztalt co slot wejscia - dluzszy element na kazdej pozycji,
// niezaleznie od kolejnosci skladnikow. Do 2026-09-27 szedl za lewym skladnikiem, a slot napisowy
// z DECLARE mial 1 B, wiec `.desc` wyjscia mowil `STRING s[1]`.
TEST(xcompiler, hash_output_schema_takes_the_longer_side) {
  auto plan = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE s STRING[8], k INTEGER STREAM ta, 1 FILE 'a.txt'
        DECLARE s STRING[16], k DOUBLE STREAM tb, 1 FILE 'b.txt'
        SELECT * STREAM h FROM ta#tb
        SELECT * STREAM g FROM tb#ta
      )");
  for (const std::string id : {"h", "g"}) {
    for (auto desc : {plan.getQuery(id).descriptorStorage(), plan.getQuery(id).descriptorFrom(plan)}) {
      desc.removeConfigurationFields();
      ASSERT_EQ(desc.size(), 2U) << id;
      EXPECT_EQ(desc[0].rtype, rdb::STRING) << id;
      EXPECT_EQ(desc.fieldSize(desc[0]), 16) << id;
      EXPECT_EQ(desc[1].rtype, rdb::DOUBLE) << id;
      EXPECT_EQ(desc.fieldSize(desc[1]), 8) << id;
    }
  }
}

// Napis ma w calym planie JEDEN zapis: `rlen = 1`, `rarray = N`, ten sam co DECLARE i `.desc`. Do
// 2026-09-27 okno AGSE (rekord wejsciowy i schemat wyjscia) zapisywalo go odwrotnie, `rlen = N`, a
// porownania ksztaltu w optymalizatorze, ktore biora rlen i rarray osobno, braly wtedy ten sam napis
// za dwa rozne pola.
TEST(xcompiler, string_fields_use_one_notation_across_the_plan) {
  auto plan   = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE s STRING[8], k INTEGER STREAM txt, 1 FILE 't.txt'
        DECLARE s STRING[16], k INTEGER STREAM wide, 1 FILE 'w.txt'
        SELECT * STREAM win FROM txt@(1,3)
        SELECT win[_] STREAM idx FROM win
        SELECT * STREAM h FROM txt#wide
        SELECT * STREAM total FROM txt+wide
      )");
  int strings = 0;
  for (auto &q : plan) {
    if (q.isCompilerDirective()) continue;
    for (const auto &f : q.lSchema) {
      if (f.field_.rtype != rdb::STRING) continue;
      ++strings;
      EXPECT_EQ(f.field_.rlen, 1) << q.id << " " << f.field_.rname;
    }
    if (q.isDeclaration()) continue;
    for (const auto &f : q.descriptorFrom(plan)) {
      if (f.rtype != rdb::STRING) continue;
      ++strings;
      EXPECT_EQ(f.rlen, 1) << q.id << " input " << f.rname;
    }
  }
  EXPECT_GT(strings, 0);  // kontrola, ktora niczego nie objela, nie jest kontrola
}

// Pole pochodne dluzsze niz 65536 odpada, choc rekord miesci sie w 1 MiB: serwer zapisuje je do
// .desc (`STRING wide_0[80000]`) i czyta przy nastepnym starcie, a gramatyka DESC ma te sama granice
// co RQL. Bez tej kontroli plan przechodzilby pierwszy start i konczyl drugi FatalError-em.
TEST(xcompiler, derived_field_length_is_limited) {
  // Szerokosc znana z parsera.
  std::string verdict = compileRql(
      "DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'\n"
      "SELECT to_string(src[0]:40000)+to_string(src[0]:40000) STREAM wide FROM src\n");
  EXPECT_TRUE(verdict.contains("Stream 'wide' field 'wide_0' has length 80000; the limit is 65536")) << verdict;

  // Szerokosc znana dopiero z inferFieldShapes(): parser nie zna typu pola zrodla.
  verdict = compileRql("DECLARE s STRING[40000] STREAM txt, 1 FILE 't.txt'\nSELECT txt[0]+txt[0] STREAM wide FROM txt\n");
  EXPECT_TRUE(verdict.contains("Stream 'wide' field 'wide_0' has length 80000; the limit is 65536")) << verdict;
}

// Koszt kompilacji i pracy rosnie z liczba elementow plaskich, nie z bajtami: rekord 1 MiB z BYTE
// to milion elementow i ~400 MB RSS juz w `-c` na jeden wezel `SELECT *` (zmierzone 2026-09-27).
TEST(xcompiler, plan_wide_element_count_is_limited) {
  std::string declarations;
  for (const auto *name : {"a", "b", "c"})
    declarations += std::string("DECLARE x BYTE[65536] STREAM ") + name + ", 1 FILE '" + name + ".txt'\n";
  declarations += "DECLARE x BYTE[65535] STREAM d, 1 FILE 'd.txt'\n";

  // 3 x 65536 + 65535 + 1 = 262144 - dokladnie granica.
  EXPECT_EQ(compileRql(declarations + "SELECT d[0] STREAM w FROM d\n"), "OK");
  // `SELECT *` materializuje 65535 pol. Wezel, na ktorym suma przekracza granice, zalezy od porzadku
  // topologicznego (niezalezne deklaracje moga stanac za w), wiec nazwy tu nie przypinamy.
  std::string verdict = compileRql(declarations + "SELECT * STREAM w FROM d\n");
  EXPECT_TRUE(verdict.contains("Plan needs 327678 record elements; the limit is 262144 (reached at stream '")) << verdict;

  // Jedna deklaracja o rekordzie 1 MiB (w granicy bajtow) to milion elementow.
  std::string sixteen;
  for (int i = 0; i < 16; ++i)
    sixteen += std::string(i == 0 ? "" : ", ") + "f" + std::to_string(i) + " BYTE[65536]";
  verdict = compileRql("DECLARE " + sixteen + " STREAM src, 1 FILE 'a.txt'\nSELECT * STREAM w FROM src\n");
  EXPECT_TRUE(verdict.contains("Plan needs 1048576 record elements; the limit is 262144 (reached at stream 'src')")) << verdict;
}

// Okno nad oknem: origin rosnie jak O_src*F, wiec dwa okna `@(1,65536)` w lancuchu daja pierwszy rekord
// po 2^32 slotach. Do 2026-09-27 int sie przepelnial i plan przechodzil; teraz to blad planu. Ten sam
// iloczyn z duzym krokiem daje origin w zakresie - odmowa dotyczy wyniku, nie rachunku posredniego.
TEST(xcompiler, agse_logical_origin_beyond_int_is_a_plan_error) {
  // covers: compiler.compiler.7~1
  const std::string source  = "DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'\nSELECT * STREAM w1 FROM src@(1,65536)\n";
  const std::string verdict = compileRql(source + "SELECT * STREAM w2 FROM w1@(1,65536)\n");
  EXPECT_TRUE(verdict.contains("Stream 'w2' has a logical origin of 4294967295 slots; the limit is 2147483647")) << verdict;
  EXPECT_EQ(compileRql(source + "SELECT * STREAM w2 FROM w1@(65536,1)\n"), "OK");
}

// Przesuniecie `>N` i okno rekordowe w liscie SELECT tylko DODAJA do origin producenta, ale w int bez
// strazy: do #647 origin bliski INT_MAX przepelnial sie, a plan przechodzil `-c` z ujemnym origin.
// Lancuch z #647 daje w5 origin 2147450886 = INT_MAX - 32761 przy budzecie elementow w normie, wiec
// dodatek 32761 trafia dokladnie w granice, a 32762 lub wiecej jest bledem planu.
TEST(xcompiler, shift_and_record_window_origin_beyond_int_is_a_plan_error) {
  // covers: compiler.compiler.7~1
  const std::string chain =
      "DECLARE a INTEGER STREAM core, 1 TEXTFILE 'd.txt'\n"
      "SELECT * STREAM w1 FROM core@(2,65533)\n"
      "SELECT * STREAM w2 FROM w1@(1,1)\n"
      "SELECT * STREAM w3 FROM w2>65536\n"
      "SELECT * STREAM w4 FROM w3>65536\n"
      "SELECT * STREAM w5 FROM w4>65536\n";

  std::string verdict = compileRql(chain + "SELECT * STREAM w6 FROM w5>65536\n");
  EXPECT_TRUE(verdict.contains("Stream 'w6' has a logical origin of 2147516422 slots; the limit is 2147483647")) << verdict;
  EXPECT_EQ(compileRql(chain + "SELECT * STREAM w6 FROM w5>32761\n"), "OK");

  // Okno rekordowe szerokosci W dodaje W-1.
  verdict = compileRql(chain + "SELECT SUMC(w5[0]:65536) STREAM w6 FROM w5\n");
  EXPECT_TRUE(verdict.contains("Stream 'w6' has a logical origin of 2147516421 slots; the limit is 2147483647")) << verdict;
  EXPECT_EQ(compileRql(chain + "SELECT SUMC(w5[0]:32762) STREAM w6 FROM w5\n"), "OK");
}

// Ogon przeplotu spoza int to blad planu (#616). Do 2026-11-10 HashStartupLatency() rzutowal wynik
// na int bez kontroli. Ogon razy interwal (glebokosc czasowa) rosnie tylko przez prawy argument `#`,
// wiec swiadek sklada najpierw lancuch x_k = s#x_(k-1) nad zrodlem o interwale 1: x10 ma interwal 1/11
// i ogon 29. Przeplot z fast daje kres A = 29 * (p+q)/q dla p/q = Delta_x10/Delta_fast: przy
// fast = 1/999999989 interwal z wynosi 1/10^9, a ogon 2636363637 > INT_MAX; przy fast = 1/100000000
// ogon wynosi 263636393 i plan przechodzi. Liczby policzono niezaleznie, dokladnie, w Pythonie.
TEST(xcompiler, hash_startup_latency_beyond_int_is_a_plan_error) {
  // covers: compiler.compiler.7~1, soperations.hash-startup-latency.2~2
  const auto plan = [](const std::string &fastInterval) {
    std::string text =
        "DECLARE a INTEGER STREAM s, 1 TEXTFILE 'a.txt'\n"
        "DECLARE b INTEGER STREAM fast, " +
        fastInterval + " TEXTFILE 'b.txt'\nSELECT * STREAM x1 FROM s#s\n";
    for (int k = 2; k <= 10; ++k)
      text += "SELECT * STREAM x" + std::to_string(k) + " FROM s#x" + std::to_string(k - 1) + "\n";
    return text + "SELECT * STREAM z FROM x10#fast\n";
  };
  const std::string verdict = compileRql(plan("1/999999989"));
  EXPECT_TRUE(verdict.contains("Stream 'z' has a startup latency of 2636363637 slots; the limit is 2147483647")) << verdict;
  EXPECT_EQ(compileRql(plan("1/100000000"), kLargestHistoryBudgetMib), "OK");
}

// Plan z #635: rozplot przeplotu 1/48000 # 60. Do 2026-11-23 ThetaStartupLatency() liczyl
// w rational<int> i dawal da tail=286. Ogony policzono niezaleznie, dokladnie, w Pythonie,
// przegladem okresu z map odczytu (Hash, Div, Mod) i warunku dostepnosci.
TEST(xcompiler, dehash_startup_latency_over_48khz_interleave_is_exact) {
  // covers: compiler.compiler.7~1, soperations.theta-startup-latency.2~1
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance,
                                                                 "DECLARE v INTEGER STREAM a, 1/48000 TEXTFILE 'a.txt'\n"
                                                                 "DECLARE v INTEGER STREAM b, 60 TEXTFILE 'b.txt'\n"
                                                                 "SELECT * STREAM c FROM a # b\n"
                                                                 "SELECT * STREAM da FROM c & 60\n"
                                                                 "SELECT * STREAM db FROM c % 1/48000\n");
  ASSERT_EQ(parseResult, "OK");
  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");
  EXPECT_EQ(instance.getQuery("c").startupLatency, 2880000);
  EXPECT_EQ(instance.getQuery("da").startupLatency, 2880000);
  EXPECT_EQ(instance.getQuery("db").startupLatency, 0);
}

// Ogon sumy spoza int to blad planu (#635), jak dla `#` i AGSE. c = a#b ma interwal 60/2880001
// i ogon 2880000, wiec ogon z = c+f wzgledem c wynosi 60/Delta_f - 1: przy f = 1/100000000 to
// 5999999999 > INT_MAX, przy f = 1/100000 - 5999999 i plan przechodzi. Liczby policzono niezaleznie
// w Pythonie z warunku dostepnosci. Do 2026-11-23 AddStartupLatency() liczyl w rational<int> i ogon
// przepelnial sie po cichu.
TEST(xcompiler, add_startup_latency_beyond_int_is_a_plan_error) {
  // covers: compiler.compiler.7~1, soperations.add-startup-latency.2~1
  const auto plan = [](const std::string &fastInterval) {
    return "DECLARE v INTEGER STREAM a, 1/48000 TEXTFILE 'a.txt'\n"
           "DECLARE v INTEGER STREAM b, 60 TEXTFILE 'b.txt'\n"
           "DECLARE v INTEGER STREAM f, " +
           fastInterval + " TEXTFILE 'f.txt'\nSELECT * STREAM c FROM a # b\nSELECT * STREAM z FROM c + f\n";
  };
  const std::string verdict = compileRql(plan("1/100000000"));
  EXPECT_TRUE(verdict.contains("Stream 'z' has a startup latency of 5999999999 slots; the limit is 2147483647")) << verdict;

  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, plan("1/100000"));
  ASSERT_EQ(parseResult, "OK");
  compiler compilerInstance(instance);
  compilerInstance.setHistoryMemoryBudget(kLargestHistoryBudgetMib);
  ASSERT_EQ(compilerInstance.compile(), "OK");
  EXPECT_EQ(instance.getQuery("z").startupLatency, 5999999);
}

// Redukcja dziala na biezacej krotce producenta i zachowuje jego interwal, wiec dziedziczy jego ogon.
// Do 2026-11-23 przeliczenie ogona przez takt (toSlots w computeStartupLatency) liczylo w rational<int>
// W*Delta/Delta i przy W*42000 > INT_MAX zanizalo ogon po cichu: r dostawal 33886 zamiast 41142858.
TEST(xcompiler, reduction_inherits_large_startup_latency) {
  // covers: compiler.compiler.7~1
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance,
                                                                 "DECLARE v INTEGER STREAM a, 7/48000 TEXTFILE 'a.txt'\n"
                                                                 "DECLARE v INTEGER STREAM b, 6000 TEXTFILE 'b.txt'\n"
                                                                 "SELECT * STREAM c FROM a # b\n"
                                                                 "SELECT * STREAM r FROM MIN(c)\n");
  ASSERT_EQ(parseResult, "OK");
  compiler compilerInstance(instance);
  compilerInstance.setHistoryMemoryBudget(kLargestHistoryBudgetMib);
  ASSERT_EQ(compilerInstance.compile(), "OK");
  ASSERT_EQ(instance.getQuery("c").rInterval, boost::rational<int>(42000, 288000007));
  ASSERT_EQ(instance.getQuery("r").rInterval, instance.getQuery("c").rInterval);
  // Swiadek lezy w obszarze przepelnienia dawnego rachunku: W*42000 > INT_MAX.
  ASSERT_GT(std::int64_t{instance.getQuery("c").startupLatency} * 42000, std::numeric_limits<int>::max());
  EXPECT_EQ(instance.getQuery("r").startupLatency, instance.getQuery("c").startupLatency);
}

// Plan z #637: pojemnosc historii zrodla przeplotu 1/48000 # 60. Wzor `#` to
// max(4, ceil(W_c*Delta_c/Delta_src) - W_src + 2), przy Delta_c = 60/2880001 i W_c = 2880000. Wartosci
// policzono niezaleznie, dokladnie, ulamkami Pythona: a 2880002, b 4, c 4 (z rozplotow `&` i `%`).
// Do 2026-11-23 wzor liczyl w rational<int>, ktory mnozyl 172800000 * 48000 i dawal a 287 - plan
// przechodzil przy budzecie 1 MiB, choc sama historia a to ok. 2,9 * 10^6 rekordow.
TEST(xcompiler, hash_capacity_over_48khz_interleave_is_exact) {
  // covers: compiler.compiler.8~1
  const std::string rql =
      "DECLARE v INTEGER STREAM a, 1/48000 TEXTFILE 'a.txt'\n"
      "DECLARE v INTEGER STREAM b, 60 TEXTFILE 'b.txt'\n"
      "SELECT * STREAM c FROM a # b\n"
      "SELECT * STREAM da FROM c & 60\n"
      "SELECT * STREAM db FROM c % 1/48000\n";
  qTree instance;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, rql);
  ASSERT_EQ(parseResult, "OK");
  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");
  ASSERT_EQ(instance.getQuery("c").startupLatency, 2880000);
  EXPECT_EQ(instance.maxCapacity.at("a"), 2880002);
  EXPECT_EQ(instance.maxCapacity.at("b"), 4);
  EXPECT_EQ(instance.maxCapacity.at("c"), 4);

  qTree budgeted;
  ASSERT_EQ(std::get<0>(parserRQLString(budgeted, rql)), "OK");
  compiler budgetedCompiler(budgeted);
  budgetedCompiler.setHistoryMemoryBudget(1);
  const std::string verdict = budgetedCompiler.compile();
  EXPECT_TRUE(verdict.contains("history_memory_mib = 1")) << verdict;
  EXPECT_TRUE(verdict.contains("largest share: stream 'a'")) << verdict;
}

// Pojemnosc spoza int to blad planu (#637), jak ogon spoza int (#635). Roznica a - k nad deklaracja
// o interwale 1/10^9 ma ogon 0 i iloraz calkowity k*10^9, wiec pojemnosc a to floor(1*k*10^9) + 2:
// przy k = 3 3000000002 > INT_MAX, przy k = 2 2000000002 i plan przechodzi. Liczby policzono
// niezaleznie ulamkami Pythona. Do 2026-11-23 iloraz interwalow liczyl rational<int> i przy k = 3
// przepelnial sie po cichu.
TEST(xcompiler, subtract_capacity_beyond_int_is_a_plan_error) {
  // covers: compiler.compiler.8~1
  const auto plan = [](const std::string &target) {
    return "DECLARE v INTEGER STREAM a, 1/1000000000 TEXTFILE 'a.txt'\nSELECT * STREAM s FROM a - " + target + "\n";
  };
  const std::string verdict = compileRql(plan("3"));
  EXPECT_TRUE(verdict.contains("Stream 'a' needs a history of 3000000002 records for stream 's'; the limit is 2147483647"))
      << verdict;

  qTree instance;
  ASSERT_EQ(std::get<0>(parserRQLString(instance, plan("2"))), "OK");
  compiler compilerInstance(instance);
  compilerInstance.setHistoryMemoryBudget(kLargestHistoryBudgetMib);
  ASSERT_EQ(compilerInstance.compile(), "OK");
  EXPECT_EQ(instance.getQuery("s").startupLatency, 0);
  EXPECT_EQ(instance.maxCapacity.at("a"), 2000000002);
}

// Petla okresu AGSE w computeRequiredCapacities liczyla (n+1+Wout)*step w int: przy F = 65536 i kroku
// 65535 to ok. 2^32 (A2 M11). Wartosc oczekiwana policzona niezaleznie, liczbami calkowitymi Pythona.
TEST(xcompiler, agse_capacity_period_is_computed_without_int_overflow) {
  // covers: compiler.compiler.8~1
  qTree plan;
  ASSERT_EQ(std::get<0>(parserRQLString(plan,
                                        "DECLARE x BYTE[65536] STREAM src, 1 FILE 'a.txt'\n"
                                        "SELECT * STREAM w FROM src@(65535,1)\n")),
            "OK");
  ASSERT_EQ(compiler(plan).compile(), "OK");
  EXPECT_EQ(plan.maxCapacity.at("src"), 3);
}

// Pamiec historii planu: pierscienie zrodel deklarowanych (SourceBuffer) i magazynow MEMORY, wycenione
// capacity x (sizeof(rdb::payload) + bajty rekordu). Budzet przychodzi z `[limits] history_memory_mib`.
TEST(xcompiler, stream_history_in_memory_is_limited_by_the_config_budget) {
  // covers: compiler.compiler.8~1
  const std::filesystem::path config =
      std::filesystem::temp_directory_path() / ("ut_compiler_budget_" + std::to_string(::getpid()) + ".toml");
  std::ofstream(config) << "[limits]\nhistory_memory_mib = 1\n";
  const AppConfig small = loadAppConfig(config.string());
  std::filesystem::remove(config);
  ASSERT_EQ(small.historyMemoryMib, 1);

  auto compileWithBudget = [](const std::string &rql, const std::optional<int> &budgetMib) {
    qTree plan;
    auto [parseResult, firstKeyword, streamName] = parserRQLString(plan, rql);
    if (parseResult != "OK") return parseResult;
    compiler compilerInstance(plan);
    if (budgetMib) compilerInstance.setHistoryMemoryBudget(*budgetMib);
    return compilerInstance.compile();
  };

  // Zrodlo deklarowane: 512 KiB na rekord, przesuniecie o 100 wymaga ~100 rekordow historii (~53 MB).
  const std::string declared = "DECLARE x DOUBLE[65536] STREAM src, 1 FILE 'a.txt'\nSELECT src[0] STREAM w FROM src>100\n";
  EXPECT_EQ(compileWithBudget(declared, std::nullopt), "OK");
  std::string verdict = compileWithBudget(declared, small.historyMemoryMib);
  EXPECT_TRUE(verdict.contains("history_memory_mib = 1")) << verdict;
  EXPECT_TRUE(verdict.contains("largest share: stream 'src'")) << verdict;

  // Magazyn MEMORY: pierscien strumienia VOLATILE, czytanego z przesunieciem.
  const std::string ring =
      "DECLARE x INTEGER STREAM src, 1 FILE 'a.txt'\n"
      "SELECT to_string(src[0]:65536) STREAM m FROM src VOLATILE\n"
      "SELECT m[0] STREAM w FROM m>100\n";
  EXPECT_EQ(compileWithBudget(ring, std::nullopt), "OK");
  verdict = compileWithBudget(ring, small.historyMemoryMib);
  EXPECT_TRUE(verdict.contains("largest share: stream 'm'")) << verdict;
}

/// Zwiniety indeks musi miescic sie w zrodle.
TEST(xcompiler, rejects_generated_field_index_beyond_source) {
  const std::string verdict = compileRql(R"(
        DECLARE cell INTEGER[4] STREAM cells, 1/10 FILE 'cells.txt'
        SELECT cells[$] STREAM cell[9] FROM cells
      )");
  EXPECT_NE(verdict, "OK");
  EXPECT_NE(verdict.find("'cells' has 4 element(s) in its FROM clause, so 'cells[4]' is out of range"), std::string::npos)
      << verdict;
}

/// Arytmetyka indeksu generatora liczona w golym int zawijala sie po cichu (A2 M10): `$+4294967296`
/// i `65536*65536+$` dawaly `cells[$]`, a `2147483647+$` w instancji 1 - indeks ujemny.
TEST(xcompiler, rejects_generated_field_index_that_does_not_fit_in_int) {
  for (const auto &[index, instance] :
       {std::pair{"$+4294967296", "cell$0"}, std::pair{"2147483647+$", "cell$1"}, std::pair{"65536*65536+$", "cell$0"}}) {
    const std::string verdict = compileRql(R"(
        DECLARE cell INTEGER[4] STREAM cells, 1/10 FILE 'cells.txt'
        SELECT cells[)" + std::string(index) +
                                           R"(] STREAM cell[2] FROM cells
      )");
    EXPECT_EQ(verdict, std::format("Stream '{}' references 'cells[{}]' - the index does not fit in int", instance, index));
  }
}

const std::string kCellFamily = R"(
        DECLARE cell INTEGER[4] STREAM cells, 1/10 FILE 'cells.txt'
        SELECT cells[$] STREAM cell[4] FROM cells
      )";

/// Indeks rodziny w FROM: przepelnienie wskazywalo po cichu inna instancje - `cell[4294967297]`
/// dawalo `cell$1` (A2 M10).
TEST(xcompiler, rejects_family_index_that_does_not_fit_in_int) {
  EXPECT_EQ(compileRql(kCellFamily + "SELECT * STREAM w FROM cell[4294967297]\n"),
            "Stream 'w' references 'cell[4294967297]' outside the range 0..3");
  EXPECT_EQ(compileRql(kCellFamily + "SELECT * STREAM w FROM cell[65536*65536+2]\n"),
            "Stream 'w' references 'cell[65536*65536+2]' outside the range 0..3");
  EXPECT_EQ(compileRql(kCellFamily + "SELECT * STREAM w[2] FROM cell[$*65536*65536]\n"),
            "Stream 'w$1' references 'cell[$*65536*65536]' - the index does not fit in int");
}

/// Ujemny numer instancji w FROM szablonu. Osobny test, bo przed poprawka konczyl FatalError-em
/// caly proces - tu binarke testow, w kanale `--reset` serwer.
TEST(xcompiler, rejects_negative_family_index_in_generator_template) {
  EXPECT_EQ(compileRql(kCellFamily + "SELECT * STREAM w[2] FROM cell[$-1]\n"),
            "Stream 'w$0' references 'cell[-1]' - stream generator index must not be negative");
}

/// Szerokosc zrodla powstaje dopiero w rozwinieciu: `[_]` daje dwa pola z jednej pozycji listy,
/// okno `@(1,3)` trzy pola z jednopolowego strumienia. Do 2026-09-14 kontrola zakresu liczyla
/// szerokosc sprzed rozwiniec i odrzucala oba zapytania z "has only 1 element(s)". Porownanie
/// z planem recznym, a nie samo "OK", bo liczy sie takze to, ze indeks trafia we wlasciwy slot.
TEST(xcompiler, generator_index_over_expanded_source_matches_hand_written_plan) {
  const auto render = [](const std::string &rql) {
    qTree plan;
    auto [parseResult, keyword, streamName] = parserRQLString(plan, rql);
    EXPECT_EQ(parseResult, "OK") << rql;
    compiler compilerInstance(plan);
    EXPECT_EQ(compilerInstance.compile(), "OK") << rql;
    return renderPlan(plan);
  };

  const std::string indexWildcard = R"(
        DECLARE a INTEGER, b INTEGER STREAM core, 1/10 FILE 'core.txt'
        SELECT core[_]*10 STREAM ten FROM core
      )";
  EXPECT_EQ(render(indexWildcard + "SELECT ten[$] STREAM ch[2] FROM ten\n"),
            render(indexWildcard + "SELECT ten[0] STREAM ch$0 FROM ten\n"
                                   "SELECT ten[1] STREAM ch$1 FROM ten\n"));

  const std::string window = R"(
        DECLARE a INTEGER STREAM core, 1/10 FILE 'core.txt'
        SELECT * STREAM win FROM core@(1,3)
        SELECT * STREAM peak FROM MAX(win)
      )";
  EXPECT_EQ(render(window + "SELECT peak[0]-win[$] STREAM gap[3] FROM peak+win\n"),
            render(window + "SELECT peak[0]-win[0] STREAM gap$0 FROM peak+win\n"
                            "SELECT peak[0]-win[1] STREAM gap$1 FROM peak+win\n"
                            "SELECT peak[0]-win[2] STREAM gap$2 FROM peak+win\n"));
}

/// Indeks poza szerokoscia PO rozwinieciu dalej jest bledem kompilacji.
TEST(xcompiler, rejects_generated_field_index_beyond_expanded_source) {
  const std::string indexWildcard = compileRql(R"(
        DECLARE a INTEGER, b INTEGER STREAM core, 1/10 FILE 'core.txt'
        SELECT core[_]*10 STREAM ten FROM core
        SELECT ten[$] STREAM ch[3] FROM ten
      )");
  EXPECT_NE(indexWildcard.find("'ten' has 2 element(s) in its FROM clause, so 'ten[2]' is out of range"), std::string::npos)
      << indexWildcard;

  const std::string window = compileRql(R"(
        DECLARE a INTEGER STREAM core, 1/10 FILE 'core.txt'
        SELECT * STREAM win FROM core@(1,3)
        SELECT * STREAM peak FROM MAX(win)
        SELECT peak[0]-win[$] STREAM gap[5] FROM peak+win
      )");
  EXPECT_NE(window.find("'win' has 3 element(s) in its FROM clause, so 'win[3]' is out of range"), std::string::npos) << window;
}

/// Ogolna granica indeksu `strumien[k]` (2026-09-14). Do tej daty recznie napisane `ten[5]` nad
/// dwupolowym `ten` kompilowalo sie do PUSH_ID za koncem bufora wejsciowego, a serwis padal przy
/// pierwszym rekordzie na `payload: flat position out of range`.
TEST(xcompiler, rejects_stream_index_beyond_from_slots) {
  const std::string indexWildcard = compileRql(R"(
        DECLARE a INTEGER, b INTEGER STREAM core, 1/10 FILE 'core.txt'
        SELECT core[_]*10 STREAM ten FROM core
        SELECT ten[5] STREAM ch5 FROM ten
      )");
  EXPECT_EQ(indexWildcard, "Stream 'ch5': stream 'ten' has 2 element(s) in its FROM clause, so 'ten[5]' is out of range");

  const std::string window = compileRql(R"(
        DECLARE a INTEGER STREAM core, 1/10 FILE 'core.txt'
        SELECT * STREAM win FROM core@(1,3)
        SELECT * STREAM peak FROM MAX(win)
        SELECT peak[0]-win[5] STREAM gap5 FROM peak+win
      )");
  EXPECT_EQ(window, "Stream 'gap5': stream 'win' has 3 element(s) in its FROM clause, so 'win[5]' is out of range");

  // Granica to sloty czytane przez zapytanie, nie szerokosc strumienia: po reduktorze jeden.
  const std::string reducer = compileRql(R"(
        DECLARE a INTEGER STREAM core, 1/10 FILE 'core.txt'
        SELECT * STREAM acc FROM core@(1,5)
        SELECT acc[1] STREAM total FROM SUMC(acc)
      )");
  EXPECT_EQ(reducer, "Stream 'total': stream 'acc' has 1 element(s) in its FROM clause, so 'acc[1]' is out of range");
}

/// Ostatni slot jest w zakresie, a okno w FROM poszerza zrodlo: `core[2]` przy `core@(1,3)`
/// czyta trzeci slot okna, choc `core` ma jedno pole - tak samo jak rozwiniete `core[_]`.
TEST(xcompiler, accepts_stream_index_on_last_from_slot) {
  EXPECT_EQ(compileRql(R"(
        DECLARE a INTEGER, b INTEGER STREAM core, 1/10 FILE 'core.txt'
        SELECT core[_]*10 STREAM ten FROM core
        SELECT ten[1] STREAM ch1 FROM ten
      )"),
            "OK");
  EXPECT_EQ(compileRql(R"(
        DECLARE a INTEGER STREAM core, 1/10 FILE 'core.txt'
        SELECT core[2] STREAM last FROM core@(1,3)
      )"),
            "OK");
}

/// Wlasna nazwa na liscie pol wskazuje rekord WEJSCIOWY (localizeFieldOffsets() jej nie
/// przesuwa), wiec granica jest szerokosc FROM, a nie jednopolowego wyjscia.
TEST(xcompiler, bounds_self_index_by_from_record) {
  EXPECT_EQ(compileRql(R"(
        DECLARE a INTEGER, b INTEGER STREAM core, 1/10 FILE 'core.txt'
        SELECT out[1] STREAM out FROM core
      )"),
            "OK");
  EXPECT_EQ(compileRql(R"(
        DECLARE a INTEGER, b INTEGER STREAM core, 1/10 FILE 'core.txt'
        SELECT out[2] STREAM out FROM core
      )"),
            "Stream 'out': the FROM record of 'out' has 2 element(s), so 'out[2]' is out of range");
}

/// Warunek reguly liczy sie na rekordzie wyjsciowym strumienia, wiec tam jest granica.
TEST(xcompiler, bounds_rule_condition_index_by_own_record) {
  const std::string query = R"(
        DECLARE a INTEGER, b INTEGER STREAM core, 1/10 FILE 'core.txt'
        SELECT core[0] STREAM y FROM core
      )";
  EXPECT_EQ(compileRql(query + "RULE r ON y WHEN y[0] > 1 DO DUMP -1 TO 1\n"), "OK");
  EXPECT_EQ(compileRql(query + "RULE r ON y WHEN y[1] > 1 DO DUMP -1 TO 1\n"),
            "Stream 'y': rule 'r' reads the record of 'y', which has 1 element(s), so 'y[1]' is out of range");
}

/// Generator nie ma wlasnej kontroli zakresu: zwiniete `ten[$]` jest zwyklym `ten[k]`, wiec
/// komunikat jest identyczny z zapisem recznym, a zrodlo poszerzone oknem przyjmuje go tak samo.
/// Do 2026-09-14 osobny przebieg generatora liczyl szerokosc strumienia i odrzucal `core[$]`
/// przy `FROM core@(1,3)`, choc reczne `core[2]` przechodzilo.
TEST(xcompiler, generator_index_bound_matches_hand_written) {
  const std::string source      = R"(
        DECLARE a INTEGER, b INTEGER STREAM core, 1/10 FILE 'core.txt'
        SELECT core[_]*10 STREAM ten FROM core
      )";
  const std::string generated   = compileRql(source + "SELECT ten[$] STREAM ch[3] FROM ten\n");
  const std::string handWritten = compileRql(source +
                                             "SELECT ten[0] STREAM ch$0 FROM ten\n"
                                             "SELECT ten[1] STREAM ch$1 FROM ten\n"
                                             "SELECT ten[2] STREAM ch$2 FROM ten\n");
  EXPECT_NE(generated, "OK");
  EXPECT_EQ(generated, handWritten);

  const auto render = [](const std::string &rql) {
    qTree plan;
    auto [parseResult, keyword, streamName] = parserRQLString(plan, rql);
    EXPECT_EQ(parseResult, "OK") << rql;
    compiler compilerInstance(plan);
    EXPECT_EQ(compilerInstance.compile(), "OK") << rql;
    return renderPlan(plan);
  };
  const std::string window = "DECLARE a INTEGER STREAM core, 1/10 FILE 'core.txt'\n";
  EXPECT_EQ(render(window + "SELECT core[$] STREAM g[3] FROM core@(1,3)\n"),
            render(window + "SELECT core[0] STREAM g$0 FROM core@(1,3)\n"
                            "SELECT core[1] STREAM g$1 FROM core@(1,3)\n"
                            "SELECT core[2] STREAM g$2 FROM core@(1,3)\n"));
}

/// Wyrazenie moze zejsc ponizej zera, zanim wyjdzie poza zrodlo - osobny komunikat.
TEST(xcompiler, rejects_negative_generated_field_index) {
  const std::string verdict = compileRql(R"(
        DECLARE cell INTEGER[4] STREAM cells, 1/10 FILE 'cells.txt'
        SELECT cells[1-$] STREAM cell[4] FROM cells
      )");
  EXPECT_NE(verdict, "OK");
  EXPECT_NE(verdict.find("must not be negative"), std::string::npos) << verdict;
}

/// Rodzina nie przezywa ekspansji: po expandStreamGenerators() istnieja tylko instancje
/// `cell$0`, `cell$1`, ... `cell[k]` na LISCIE POL znaczy wiec „slot k strumienia cell", tak
/// samo jak wszedzie indziej, i zadnej instancji nie wskazuje - indeksem rodziny `[]` jest
/// wylacznie w klauzuli FROM. Instancja jest osiagalna wlasna nazwa (`$` jest zwyklym znakiem
/// ID), wiec komunikat ma ja podac; do 2026-08-31 mowil tylko „there is no stream or field",
/// o strumieniu, ktory autor przed chwila zadeklarowal.
TEST(xcompiler, family_reference_in_select_list_points_at_the_instance_name) {
  const std::string verdict = compileRql(R"(
        DECLARE cell INTEGER[4] STREAM cells, 1/10 FILE 'cells.txt'
        SELECT cells[$] STREAM cell[4] FROM cells
        SELECT cell[0] STREAM wynik FROM cell[0]+cell[1]
      )");
  EXPECT_NE(verdict, "OK");
  EXPECT_NE(verdict.find("stream generator family"), std::string::npos) << verdict;
  EXPECT_NE(verdict.find("cell$0[0]"), std::string::npos) << verdict;
}

/// Druga polowa tej samej reguly: droga wskazana w komunikacie musi dzialac.
TEST(xcompiler, family_instance_is_addressable_by_its_physical_name) {
  auto plan = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE cell INTEGER[4] STREAM cells, 1/10 FILE 'cells.txt'
        SELECT cells[$] STREAM cell[4] FROM cells
        SELECT cell$0[0] + cell$1[0] STREAM wynik FROM cell[0]+cell[1]
      )");
  EXPECT_EQ(plan.getQuery("wynik").lSchema.size(), 1u);
}

/// Poza szablonem `$` nie ma czego oznaczac.
TEST(xcompiler, rejects_ordinal_outside_generator) {
  const std::string verdict = compileRql(R"(
        DECLARE cell INTEGER[4] STREAM cells, 1/10 FILE 'cells.txt'
        SELECT cells[$] STREAM plain FROM cells
      )");
  EXPECT_NE(verdict, "OK");
  EXPECT_NE(verdict.find("outside a stream generator"), std::string::npos) << verdict;
}

/// Odwolanie do nieistniejacej instancji rodziny.
TEST(xcompiler, rejects_reference_beyond_family_range) {
  const std::string verdict = compileRql(R"(
        DECLARE cell INTEGER[4] STREAM cells, 1/10 FILE 'cells.txt'
        SELECT cells[$] STREAM cell[4] FROM cells
        SELECT * STREAM w FROM cell[9]
      )");
  EXPECT_NE(verdict, "OK");
  EXPECT_NE(verdict.find("outside the range 0..3"), std::string::npos) << verdict;
}

/// Jedna nazwa pliku nie obsluzy N strumieni.
TEST(xcompiler, rejects_file_directive_on_generator) {
  const std::string verdict = compileRql(R"(
        DECLARE cell INTEGER[4] STREAM cells, 1/10 FILE 'cells.txt'
        SELECT cells[$] STREAM cell[4] FROM cells FILE 'one.dat'
      )");
  EXPECT_NE(verdict, "OK");
  EXPECT_NE(verdict.find("FILE directive"), std::string::npos) << verdict;
}

/// Nazwa fizyczna instancji jest zwyklym identyfikatorem, wiec moze zderzyc sie z recznie
/// zadeklarowanym strumieniem. Ciche nadpisanie byloby tu najgorszym z wyjsc.
TEST(xcompiler, rejects_collision_with_existing_stream) {
  const std::string verdict = compileRql(R"(
        DECLARE cell INTEGER[4] STREAM cells, 1/10 FILE 'cells.txt'
        SELECT cells[$] STREAM cell[4] FROM cells
        SELECT cells[0] STREAM cell$2 FROM cells
      )");
  EXPECT_NE(verdict, "OK");
  EXPECT_NE(verdict.find("collides"), std::string::npos) << verdict;
}

/// Strumien o schemacie z dzikiego indeksu `[_]` skonsumowany przez zlaczenie. Rozwiniecie `[_]`
/// bylo kiedys osobnym przebiegiem piec krokow po materializacji schematow, wiec buildOutputSchema()
/// kopiowal liste pol zrodla, gdy ta miala jeszcze jedno pole zastepcze: zlaczenie dostawalo dwa
/// pola zamiast trzech, a przesuniecie drugiego argumentu bylo juz liczone z prawidlowej szerokosci.
/// Schemat rozjezdzal sie z ukladem rekordu i wykonanie zamieralo bez bledu.
TEST(xcompiler, index_wildcard_schema_survives_being_joined) {
  qTree wildcard;
  auto [wildParse, wildKeyword, wildName] = parserRQLString(wildcard, R"(
        DECLARE c INTEGER[4] STREAM src, 1 FILE 'src.txt'
        SELECT src[0] STREAM x FROM src
        SELECT src[1] STREAM y FROM src
        SELECT * STREAM j FROM x+y
        SELECT to_integer(j[_]) STREAM w FROM j
        SELECT * STREAM out FROM w+x
      )");
  ASSERT_EQ(wildParse, "OK");
  compiler wildcardCompiler(wildcard);
  ASSERT_EQ(wildcardCompiler.compile(), "OK");

  // Zlaczenie ma trzy pola, a nie dwa, i offsety sa ciagle: w_0,w_1 z lewej, x_2 z prawej.
  auto &joined = wildcard.getQuery("out");
  ASSERT_EQ(joined.lSchema.size(), 3u);
  EXPECT_EQ(joined.descriptorStorage().flatElementCount(), 3);

  // Rownowaznosc z recznym zapisem: `[_]` ma byc czystym skrotem, nie osobna sciezka kompilacji.
  qTree handWritten;
  auto [manParse, manKeyword, manName] = parserRQLString(handWritten, R"(
        DECLARE c INTEGER[4] STREAM src, 1 FILE 'src.txt'
        SELECT src[0] STREAM x FROM src
        SELECT src[1] STREAM y FROM src
        SELECT * STREAM j FROM x+y
        SELECT to_integer(j[0]), to_integer(j[1]) STREAM w FROM j
        SELECT * STREAM out FROM w+x
      )");
  ASSERT_EQ(manParse, "OK");
  compiler handWrittenCompiler(handWritten);
  ASSERT_EQ(handWrittenCompiler.compile(), "OK");

  EXPECT_EQ(renderPlan(wildcard), renderPlan(handWritten));
}

// --- Szerokosc `[_]` liczona ze schematu klauzuli FROM ---------------------------
//
// `x[_]` znaczy „wszystkie sloty, ktore x wnosi do rekordu czytanego przez to zapytanie",
// a nie „wlasna szerokosc strumienia x". Do 2026-08-29 expandIndexWildcards() bralo te druga,
// wiec `x[_]` przy `FROM x@(1,5)+y` rozwijalo sie do JEDNEGO skladnika zamiast pieciu.
// Trybem porazki byl CICHY ZLY WYNIK: plan sie kompilowal, offsety liczone pozniej przez
// collectTransitiveOffsets() byly poprawne, tylko splot miec mial piec tapow, a mial jeden.

namespace {

/// Programy pol zapytania jako tekst - do porownan schematu miedzy dwoma zapisami planu.
/// Sam program klauzuli FROM sie rozni (raz nazwane okno, raz substrat kompilatora), wiec
/// porownanie idzie po tym, co zapytanie LICZY, a nie po nazwie wezla, z ktorego czyta.
std::string fieldPrograms(query &q) {
  std::ostringstream out;
  for (auto &f : q.lSchema) {
    out << f.field_.rname << ":";
    for (auto &t : f.lProgram)
      out << t << ";";
    out << "\n";
  }
  return out.str();
}

}  // namespace

TEST(xcompiler, index_wildcard_width_comes_from_the_from_clause) {
  auto namedWindow  = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/500 FILE 'a.txt'
        DECLARE c INTEGER[5] STREAM coef, 1 FILE 'c.txt'
        SELECT * STREAM w FROM a@(1,5)
        SELECT w[_]*coef[_] STREAM prod FROM w+coef
        SELECT prod[0] STREAM out FROM SUMC(prod)
      )");
  auto inlineWindow = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/500 FILE 'a.txt'
        DECLARE c INTEGER[5] STREAM coef, 1 FILE 'c.txt'
        SELECT a[_]*coef[_] STREAM prod FROM a@(1,5)+coef
        SELECT prod[0] STREAM out FROM SUMC(prod)
      )");

  auto &namedProduct  = namedWindow.getQuery("prod");
  auto &inlineProduct = inlineWindow.getQuery("prod");

  // Piec tapow, nie jeden - i te same offsety, bo `[_]` ma byc czystym skrotem.
  EXPECT_EQ(inlineProduct.lSchema.size(), 5u);
  EXPECT_EQ(fieldPrograms(inlineProduct), fieldPrograms(namedProduct));
  EXPECT_EQ(inlineProduct.descriptorFrom(inlineWindow), namedProduct.descriptorFrom(namedWindow));
  EXPECT_EQ(inlineProduct.rInterval, namedProduct.rInterval);
  EXPECT_EQ(inlineProduct.logicalOrigin, namedProduct.logicalOrigin);
  EXPECT_EQ(inlineProduct.startupLatency, namedProduct.startupLatency);

  // Rownosc musi siegac wyniku, nie tylko wezla posredniego.
  EXPECT_EQ(fieldPrograms(inlineWindow.getQuery("out")), fieldPrograms(namedWindow.getQuery("out")));
  EXPECT_EQ(inlineWindow.getQuery("out").startupLatency, namedWindow.getQuery("out").startupLatency);
}

// Bezposredni operand zachowuje sie jak dotad - to jest zapis uzywany w calym korpusie
// (`examples/ecg/*`, `select_cse_commutative_add`), wiec poprawka nie moze go ruszyc.
TEST(xcompiler, index_wildcard_over_direct_operands_is_unchanged) {
  auto plan = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE c INTEGER[4] STREAM src, 1 FILE 'src.txt'
        DECLARE d INTEGER[4] STREAM other, 1 FILE 'other.txt'
        SELECT src[_]*other[_] STREAM p FROM src+other
      )");
  EXPECT_EQ(plan.getQuery("p").lSchema.size(), 4u);
}

// Reduktor zwija krotnosc do jednego slotu, wiec `a[_]` pod nim znaczy JEDEN skladnik.
// Szerokosc bierze sie z wezla stojacego w FROM, a nie z dna lancucha.
TEST(xcompiler, index_wildcard_under_a_reducer_is_one_slot) {
  auto plan = compilePlan(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/500 FILE 'a.txt'
        SELECT a[_] STREAM s FROM SUMC(a@(1,5))
      )");
  EXPECT_EQ(plan.getQuery("s").lSchema.size(), 1u);
}

// Nazwa nieobecna w klauzuli FROM nie ma w tym schemacie zadnej szerokosci. Do 2026-08-29
// dostawala wlasna szerokosc strumienia o tej nazwie, czyli liczbe wzieta z innego schematu.
TEST(xcompiler, index_wildcard_over_a_stream_outside_from_is_refused) {
  const auto verdict = compileRql(R"(
        SUBSTRAT 'memory'
        DECLARE c INTEGER[4] STREAM src, 1 FILE 'src.txt'
        DECLARE d INTEGER[4] STREAM other, 1 FILE 'other.txt'
        SELECT other[_] STREAM p FROM src
      )");
  EXPECT_NE(verdict, "OK");
  EXPECT_NE(verdict.find("contiguous"), std::string::npos) << verdict;
}

// Okno nad konkatenacja przeplata sloty skladowych (a,b,a,b,...), wiec wklad `a` nie jest
// spojnym blokiem i nie opisuje go zadna pojedyncza szerokosc. Odmowa zamiast zgadywania.
TEST(xcompiler, index_wildcard_through_a_width_changing_join_is_refused) {
  const auto verdict = compileRql(R"(
        SUBSTRAT 'memory'
        DECLARE v INTEGER STREAM a, 1/500 FILE 'a.txt'
        DECLARE w INTEGER STREAM b, 1/500 FILE 'b.txt'
        SELECT a[_] STREAM p FROM (a+b)@(1,5)
      )");
  EXPECT_NE(verdict, "OK");
  EXPECT_NE(verdict.find("contiguous"), std::string::npos) << verdict;
}

// Indeks pola w PUSH_ID jest PLASKI: `f FLOAT[4]` zajmuje cztery indeksy, wiec `src[1]` to
// `f[1]`, a nie kolejne pole schematu. Odwzorowanie liczone wprost po pozycji w lSchema
// dawalo tu FLOAT-owi typ nastepnego pola - a to nie jest „typ nieznany", tylko typ ZLY:
// regula D przepisywalaby na `^` mnozenie zmiennoprzecinkowe, ktorego przepisac nie wolno.
TEST(xcompiler, field_type_lookup_uses_flat_element_index) {
  // covers: exprsimplify.simplify-expression.3~1
  auto floatArray = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE f FLOAT[4], n INTEGER STREAM src, 1 FILE 'a.txt'\n"
      "SELECT src[1]*src[1] STREAM t FROM src\n");
  const auto &floatField = floatArray.getQuery("t").lSchema.front();
  EXPECT_EQ(std::ranges::count_if(floatField.lProgram, [](const token &tk) { return tk.getCommandID() == POWER; }), 0)
      << "mnozenie FLOAT nie moze zostac przepisane na potege";

  // Kontrola dodatnia na tym samym ksztalcie schematu: dla tablicy INTEGER przepisanie
  // ma zadzialac na KAZDYM elemencie, nie tylko na zerowym. Bez agresywnych przepisan
  // zostaje mnozenie - przelaczniki zmieniaja POSTAC programu, nigdy jego wynik.
  auto intArray = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE v INTEGER[4], n INTEGER STREAM src, 1 FILE 'a.txt'\n"
      "SELECT src[0]*src[0], src[3]*src[3] STREAM t FROM src\n");
#if RDB_OPT_SIMPLIFY_EXPRESSIONS && aggressive_expr_optimization
  const command_id expected = POWER;
#else
  const command_id expected = MULTIPLY;
#endif
  for (const auto &item : intArray.getQuery("t").lSchema)
    EXPECT_EQ(std::ranges::count_if(item.lProgram, [expected](const token &tk) { return tk.getCommandID() == expected; }), 1)
        << "pole " << item.field_.rname;
}

// ---------------------------------------------------------------------------
// Typ pola wyjsciowego (pozycja 12 w paper-arXiv/debs/done/requested.md)
// ---------------------------------------------------------------------------

namespace {

/// Pole schematu strumienia po numerze pozycji - typ i szerokosc, czyli to, co trafia
/// do deskryptora artefaktu.
const rdb::rField &outputField(qTree &plan, const std::string &streamId, const int position) {
  const auto &schema = plan.getQuery(streamId).lSchema;
  auto it            = schema.begin();
  std::advance(it, position);
  return it->field_;
}

}  // namespace

// Pole zadeklarowane jako STRING ma dotrzec do deskryptora wyjscia. Do 2026-08-30 `SELECT txt`
// dawalo pole INTEGER wypelnione zerami: parser nie zna typow pol obcych strumieni, a innego
// wnioskowania nie bylo.
TEST(xcompiler, string_field_reaches_output_descriptor) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE txt STRING[8], k INTEGER STREAM src, 1 FILE 'src.txt'\n"
      "SELECT txt, k STREAM dst FROM src\n");

  const auto &text = outputField(plan, "dst", 0);
  EXPECT_EQ(text.rtype, rdb::STRING);
  EXPECT_EQ(text.rlen * text.rarray, 8);

  // Kontrola, ze przebieg podnosi WYLACZNIE napisy - sasiednie pole liczbowe zostaje.
  EXPECT_EQ(outputField(plan, "dst", 1).rtype, rdb::INTEGER);
}

// Ten sam typ musi przejsc przez strumien posredni: przebieg liczy punkt staly, bo na tym
// etapie qTree jest posortowane po interwale, a nie topologicznie.
TEST(xcompiler, string_type_propagates_through_intermediate_stream) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE txt STRING[8], k INTEGER STREAM src, 1 FILE 'src.txt'\n"
      "SELECT txt STREAM mid FROM src\n"
      "SELECT mid[0] STREAM dst FROM mid\n");

  const auto &text = outputField(plan, "dst", 0);
  EXPECT_EQ(text.rtype, rdb::STRING);
  EXPECT_EQ(text.rlen * text.rarray, 8);
}

// Typ wyniku, nie pierwszy napotkany literal. `to_integer('42')+k` jest liczba, mimo ze
// literal tekstowy stoi w programie przed dodawaniem.
TEST(xparser, string_literal_inside_numeric_expression_does_not_make_string_field) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER, b INTEGER STREAM src, 1 FILE 'src.txt'\n"
      "SELECT to_integer('42')+a STREAM dst FROM src\n");

  EXPECT_EQ(outputField(plan, "dst", 0).rtype, rdb::INTEGER);
}

// Odwrotny kierunek dziala jak dotad i ma pilnowana szerokosc: `to_string(expr : N)` daje
// pole N-bajtowe, a konkatenacja sumuje szerokosci skladnikow (16 + 5 = 21). Ta sama liczba
// stoi we wzorcu testu integracyjnego issue128_numeric_to_string.
TEST(xparser, to_string_width_survives_concatenation) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER, b INTEGER STREAM src, 1 FILE 'src.txt'\n"
      "SELECT to_string(src[0]:16)+'_test', to_string(src[1]:16), to_string(src[0]) STREAM dst FROM src\n");

  const auto &concatenated = outputField(plan, "dst", 0);
  EXPECT_EQ(concatenated.rtype, rdb::STRING);
  EXPECT_EQ(concatenated.rlen * concatenated.rarray, 21);

  const auto &declared = outputField(plan, "dst", 1);
  EXPECT_EQ(declared.rtype, rdb::STRING);
  EXPECT_EQ(declared.rlen * declared.rarray, 16);

  // Bez zadeklarowanej szerokosci zostaje domyslna kToStringDefaultWidth.
  const auto &fallback = outputField(plan, "dst", 2);
  EXPECT_EQ(fallback.rtype, rdb::STRING);
  EXPECT_EQ(fallback.rlen * fallback.rarray, kToStringDefaultWidth);
}

// Funkcja o argumencie tekstowym i wyniku liczbowym. Zaden inny test nie pokrywa tego
// kierunku, a jest on wrazliwy: inferStringWidth widzi na stosie napis (PUSH_ID nad polem
// STRING) i musi go ZDJAC przy CALL, zamiast przepuscic do pola wyjsciowego.
TEST(xcompiler, length_over_string_field_yields_integer_field) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE txt STRING[8], k INTEGER STREAM src, 1 FILE 'src.txt'\n"
      "SELECT Length(txt), txt STREAM dst FROM src\n");

  EXPECT_EQ(outputField(plan, "dst", 0).rtype, rdb::INTEGER);

  // Kontrola, ze zdjecie napisu przy CALL nie psuje sasiedniego pola tekstowego.
  const auto &text = outputField(plan, "dst", 1);
  EXPECT_EQ(text.rtype, rdb::STRING);
  EXPECT_EQ(text.rlen * text.rarray, 8);
}

// MIGRACJA KONTRAKTU (pozycja 16 w paper-arXiv/debs/done/requested.md, granice 1 i 2).
//
// Do 2026-09-11 ten test pinowal regule „INTEGER, chyba ze OSTATNIM tokenem programu jest
// to_float albo to_double": `Ceil(x)` nad DOUBLE dawalo pole INTEGER, a czysty odczyt
// `src[1]` gubil typ producenta. Obie odpowiedzi byly niezgodne z tym, co liczy
// expressionEvaluator - `callFun()` rzutuje wynik z powrotem na typ argumentu, a odczyt pola
// oddaje wartosc w typie tego pola - wiec deskryptor opisywal cos innego niz payload.
//
// Typ pola ustala teraz compiler::inferFieldShapes() z calego programu ONP.
TEST(xparser, numeric_result_types_follow_the_evaluator) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER, b DOUBLE STREAM src, 1 FILE 'src.txt'\n"
      "SELECT Ceil(src[1]), src[1], to_float(src[0]), to_double(src[0]) STREAM dst FROM src\n");

  // `Ceil` liczy w double i wraca rzutem na typ ARGUMENTU - patrz callFun().
  EXPECT_EQ(outputField(plan, "dst", 0).rtype, rdb::DOUBLE);
  // Czysty odczyt pola zachowuje typ i dlugosc producenta.
  EXPECT_EQ(outputField(plan, "dst", 1).rtype, rdb::DOUBLE);
  EXPECT_EQ(outputField(plan, "dst", 1).rlen, static_cast<int>(sizeof(double)));
  EXPECT_EQ(outputField(plan, "dst", 2).rtype, rdb::FLOAT);
  EXPECT_EQ(outputField(plan, "dst", 3).rtype, rdb::DOUBLE);
}

// Pole tablicowe `T[N]` opisuje ten sam rekord co N pol skalarnych `T`, wiec kazdy
// strumien POCHODNY musi wydac z obu zapisow schemat tej samej szerokosci.
//
// Do 2026-08-30 nie wydawal: rozwiniecie `*` i buildOutputSchema() liczyly WPISY schematu
// zrodla, a nie sloty plaskie rekordu. `SELECT * FROM x` nad `INTEGER[24]` dawalo jedno
// pole zamiast dwudziestu czterech, a numeracja `zrodlo[offset]` rozjezdzala sie z ukladem
// rekordu - po cichu, bo plan kompilowal sie bez bledu. Sama deklaracja zachowuje `T[N]`:
// splaszczenie dotyczy wylacznie schematow pochodnych.
TEST(xcompiler, derived_schema_width_is_flat_for_array_fields) {
  const std::vector<std::pair<std::string, std::string>> forms{
      {"passthrough", "src"},        //
      {"shift", "src>1"},            //
      {"window", "src@(3,3)"},       //
      {"concatenation", "src+src"},  //
      {"interleave", "src#src"},     //
      {"reduction", "SUMC(src)"}     //
  };

  for (int width : {2, 3, 5}) {
    std::string fields;
    for (int i = 0; i < width; ++i)
      fields += (i ? ", f" : "f") + std::to_string(i) + " INTEGER";

    for (const auto &[label, from] : forms) {
      const std::string header = "SUBSTRAT 'memory'\nDECLARE ";
      const std::string tail   = " STREAM src, 1/10 FILE 'src.txt'\nSELECT * STREAM dst FROM " + from + "\n";

      auto scalarPlan = compilePlan(header + fields + tail);
      auto arrayPlan  = compilePlan(header + "f INTEGER[" + std::to_string(width) + "]" + tail);

      const std::string trace = label + ", width=" + std::to_string(width);

      // Zalozenie testu: rozne zapisy TEGO SAMEGO rekordu zrodlowego.
      ASSERT_EQ(scalarPlan.getQuery("src").lSchema.size(), static_cast<size_t>(width)) << trace;
      ASSERT_EQ(arrayPlan.getQuery("src").lSchema.size(), 1u) << trace;
      ASSERT_EQ(arrayPlan.getQuery("src").descriptorStorage().flatElementCount(),
                scalarPlan.getQuery("src").descriptorStorage().flatElementCount())
          << trace;

      auto &scalarDst = scalarPlan.getQuery("dst");
      auto &arrayDst  = arrayPlan.getQuery("dst");
      EXPECT_EQ(arrayDst.lSchema.size(), scalarDst.lSchema.size()) << trace;
      EXPECT_EQ(arrayDst.descriptorStorage().flatElementCount(), scalarDst.descriptorStorage().flatElementCount()) << trace;
      EXPECT_EQ(arrayDst.descriptorStorage().getSizeInBytes(), scalarDst.descriptorStorage().getSizeInBytes()) << trace;
      EXPECT_EQ(arrayDst.rInterval, scalarDst.rInterval) << trace;
      EXPECT_EQ(arrayDst.logicalOrigin, scalarDst.logicalOrigin) << trace;
      EXPECT_EQ(arrayDst.startupLatency, scalarDst.startupLatency) << trace;
    }
  }
}

// Agregat okna REKORDOWEGO w liscie SELECT: `AGG(pole : szerokosc)`.
//
// Rodzina ORTOGONALNA wobec `FROM MIN(strumien)`: tamten redukuje pola JEDNEGO rekordu,
// ten redukuje `szerokosc` kolejnych rekordow, a przy polu tablicowym `szerokosc*N` wartosci.
//
// Okno jest PRZESUWNE co rekord i innego kroku miec nie moze - kazda zmiana taktu nalezy do
// klauzuli FROM. Stad brzeg:
//   interwal = interwal zrodla
//   origin   = origin zrodla + szerokosc - 1
//   ogon     = ogon zrodla
namespace {
std::string compileStatus(const std::string &rql) {
  qTree instance;
  auto [parseResult, keyword, streamName] = parserRQLString(instance, rql);
  if (parseResult != "OK") return parseResult;
  compiler compilerInstance(instance);
  return compilerInstance.compile();
}
}  // namespace

// Lista SELECT NIE rusza osi czasu - to jest wlasnie powod, dla ktorego trzeci czlon
// `AGG(pole : szerokosc : krok)` zostal usuniety 31.08.2026. Mnozyl interwal wyjscia przez
// krok, czyli byl jedyna konstrukcja tego jezyka, w ktorej takt strumienia wynikal z listy
// SELECT, a nie z klauzuli FROM. Okno co k rekordow zapisuje sie dzis po stronie FROM.
TEST(xcompiler, window_aggregate_never_changes_the_output_interval) {
  for (const int width : {1, 2, 5}) {
    auto plan = compilePlan(
        "SUBSTRAT 'memory'\n"
        "DECLARE a INTEGER[3] STREAM src, 1/10 FILE 'src.txt'\n"
        "SELECT MIN(a[0] : " +
        std::to_string(width) + ") STREAM dst FROM src\n");

    auto &dst = plan.getQuery("dst");
    EXPECT_EQ(dst.rInterval, boost::rational<int>(1, 10)) << "width=" << width;
    EXPECT_EQ(dst.startupLatency, 0) << "width=" << width;
  }

  // Trzeci czlon nie jest juz skladnia. Bez tej kontroli test wyzej przechodzilby takze
  // wtedy, gdyby krok wrocil do gramatyki i tylko przestal byc uzywany.
  const auto [parseResult, diagnostics] = parseCapturingStderr(
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER[3] STREAM src, 1/10 FILE 'src.txt'\n"
      "SELECT MIN(a[0] : 2 : 2) STREAM dst FROM src\n");
  EXPECT_NE(parseResult, "OK");
  // Trzeci wiersz przekazanego tekstu - numer wiersza jest czescia komunikatu.
  EXPECT_TRUE(parseResult.contains("line 3:")) << parseResult;
  EXPECT_TRUE(parseResult.contains("expecting ')'")) << parseResult;
  EXPECT_TRUE(diagnostics.contains("expecting ')'")) << diagnostics;
}

TEST(xcompiler, window_aggregate_origin_covers_the_whole_window) {
  for (const int width : {1, 2, 7}) {
    auto plan = compilePlan(
        "SUBSTRAT 'memory'\n"
        "DECLARE a INTEGER STREAM src, 1 FILE 'src.txt'\n"
        "SELECT SUMC(a : " +
        std::to_string(width) + ") STREAM dst FROM src\n");
    // origin = origin zrodla + szerokosc - 1: dopiero wtedy caly zakres okna, ktore konczy
    // sie na rekordzie n, miesci sie w istniejacym strumieniu.
    EXPECT_EQ(plan.getQuery("dst").logicalOrigin, width - 1) << "width=" << width;
    // Ogon zostaje ogonem zrodla - okno czeka dokladnie tyle co czysty przepis.
    EXPECT_EQ(plan.getQuery("dst").startupLatency, 0) << "width=" << width;
  }

  // Sciezka wyrazeniowa czeka tak samo: wartosc powstaje dopiero z PELNEGO okna, a wczesniejsze
  // sloty nie sa rekordami (ani zerami, ani NULL-ami - zasada brzegu strumienia z query.hpp).
  for (const int width : {1, 2, 7}) {
    auto plan = compilePlan(
        "SUBSTRAT 'memory'\n"
        "DECLARE a INTEGER, b INTEGER STREAM src, 1 FILE 'src.txt'\n"
        "SELECT SUMC(a * 2 + b : " +
        std::to_string(width) + ") STREAM dst FROM src\n");
    EXPECT_EQ(plan.getQuery("dst").logicalOrigin, width - 1) << "width=" << width;
    EXPECT_EQ(plan.getQuery("dst").startupLatency, 0) << "width=" << width;
  }

  // Kilka okien w jednej liscie SELECT: rekord powstaje dopiero, gdy definiuja sie WSZYSTKIE
  // jego pola, wiec origin bierze NAJSZERSZE okno.
  auto mixed = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER, b INTEGER STREAM src, 1 FILE 'src.txt'\n"
      "SELECT MIN(a : 2), MAX(a + b : 5), AVG(b : 3) STREAM dst FROM src\n");
  EXPECT_EQ(mixed.getQuery("dst").logicalOrigin, 4);
}

// Wynik idzie ta sama regula promocji co reduktory strumieniowe (reductionResultField):
// zrodlo arytmetyczne daje RATIONAL, zeby srednia nie tracila dokladnosci na rzutowaniu.
TEST(xcompiler, window_aggregate_result_type_follows_the_reduction_rule) {
  // covers: query.query.7~1
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER, d DOUBLE STREAM src, 1 FILE 'src.txt'\n"
      "SELECT AVG(a : 4), AVG(d : 4), to_double(MIN(a : 4)) STREAM dst FROM src\n");

  EXPECT_EQ(outputField(plan, "dst", 0).rtype, rdb::RATIONAL);
  EXPECT_EQ(outputField(plan, "dst", 1).rtype, rdb::DOUBLE);
  // Typ narzucony funkcja zewnetrzna zostaje nietkniety.
  EXPECT_EQ(outputField(plan, "dst", 2).rtype, rdb::DOUBLE);
}

// `to_integer` nad oknem jest tak samo jawnym wyborem typu jak `to_double`, ale parser nie
// zapisuje go w typie pola: `to_integer` zostawia domyslny INTEGER, czyli ten sam sentinel,
// ktory znaczy „autor nic nie powiedzial". Do 2026-08-31 resolveWindowAggregates() nadpisywalo
// go wiec typem redukcji i `to_integer(AVG(a:4))` szlo do artefaktu jako RATIONAL, wbrew
// wywolaniu stojacemu w programie pola.
TEST(xcompiler, explicit_to_integer_outranks_the_window_reduction_type) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER STREAM src, 1 FILE 'src.txt'\n"
      "SELECT to_integer(AVG(a : 4)), AVG(a : 4), to_integer(AVG(a : 4)) + 1 STREAM dst FROM src\n");

  EXPECT_EQ(outputField(plan, "dst", 0).rtype, rdb::INTEGER);
  // Bez rzutowania typ nadal bierze sie z reguly redukcji.
  EXPECT_EQ(outputField(plan, "dst", 1).rtype, rdb::RATIONAL);
  // Granica z 2026-08-31 ZAMKNIETA (pozycja 16, granica 3). Rzutowanie schowane pod
  // arytmetyka wygrywa tak samo jak stojace na koncu, bo rozstrzyga caly program, a nie
  // jego ostatni token: `to_integer(...)` daje INTEGER, a `INTEGER + 1` zostaje INTEGER-em.
  EXPECT_EQ(outputField(plan, "dst", 2).rtype, rdb::INTEGER);
}

// Agregaty o tym samym zrodle, polu i szerokosci dziela JEDNO przejscie po oknie.
// Rozny ksztalt to rozna grupa - inaczej `MAX(a:2)` czytalby okno `MAX(a:3)`.
TEST(xcompiler, window_aggregates_of_one_shape_share_a_group) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER, b INTEGER STREAM src, 1 FILE 'src.txt'\n"
      "SELECT MIN(a : 2), MAX(a : 2), SUMC(a : 2), AVG(a : 2) STREAM same FROM src\n"
      "SELECT MIN(a : 3), MIN(b : 2) STREAM other FROM src\n");

  // Cztery agregaty o jednym ksztalcie to JEDNO przejscie po oknie.
  EXPECT_EQ(plan.getQuery("same").windowGroups.size(), 1u);
  // Rozny ksztalt to rozna grupa, inaczej MAX(a:2) czytalby okno MAX(a:3).
  EXPECT_EQ(plan.getQuery("other").windowGroups.size(), 2u);
}

// Okno adresuje JEDEN slot plaski rekordu zrodla - redukuje po czasie, nie po elementach
// jednego rekordu. Nazwa tablicy nie jest nazwa pola, wiec argumentem jest element `a[k]`.
TEST(xcompiler, window_group_addresses_a_single_flat_slot) {
  // covers: compiler.compiler.6~1
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER[3], c INTEGER STREAM src, 1 FILE 'src.txt'\n"
      "SELECT MIN(a[0] : 2), MIN(a[2] : 2), MIN(c : 2) STREAM dst FROM src\n");

  const auto &groups = plan.getQuery("dst").windowGroups;
  ASSERT_EQ(groups.size(), 3u);
  EXPECT_EQ(groups[0].slot, 0);
  EXPECT_EQ(groups[1].slot, 2);
  // Pole skalarne stoi ZA tablica, wiec jego slot to 3, nie 1: numeracja idzie po slotach
  // plaskich rekordu, nie po wpisach schematu.
  EXPECT_EQ(groups[2].slot, 3);
}

// Gola nazwa tablicy nie jest odwolaniem do pola i nie moze przejsc - ani w oknie, ani
// w zwyklym wyrazeniu. Do 2026-08-31 pierwsze czytalo wszystkie elementy naraz (redukcja
// po kanalach zamiast po czasie), drugie po cichu element zerowy.
TEST(xcompiler, bare_array_name_is_not_a_field_reference) {
  const std::string declare =
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER[3] STREAM src, 1 FILE 'src.txt'\n";

  EXPECT_NE(compileStatus(declare + "SELECT MIN(a : 2) STREAM dst FROM src\n"), "OK");
  EXPECT_NE(compileStatus(declare + "SELECT a STREAM dst FROM src\n"), "OK");
  // Indeks poza tablica tez jest bledem, a nie odczytem sasiedniego pola.
  EXPECT_NE(compileStatus(declare + "SELECT a[3] STREAM dst FROM src\n"), "OK");
  // Nieznana nazwa idzie tym samym kanalem, a nie wyjatkiem przerywajacym proces.
  EXPECT_NE(compileStatus(declare + "SELECT nosuch STREAM dst FROM src\n"), "OK");
  EXPECT_NE(compileStatus(declare + "SELECT nosuch[0] STREAM dst FROM src\n"), "OK");
  // Postac poprawna.
  EXPECT_EQ(compileStatus(declare + "SELECT MIN(a[0] : 2), a[2] STREAM dst FROM src\n"), "OK");
}

// Trzy zapisy TEGO SAMEGO okna: nazwa pola, slot rekordu zrodla i slot payloadu WEJSCIOWEGO
// (czyli wlasna nazwa zapytania). Wszystkie znacza to samo, wiec dziela jedna grupe.
//
// Trzeci zapis do 2026-08-31 zakladal grupe nad strumieniem, KTORY WLASNIE POWSTAWAL: okno
// czytalo wyjscie konsumenta zamiast historii jego zrodla.
TEST(xcompiler, window_argument_spellings_describe_one_window) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER[3], c INTEGER STREAM src, 1 FILE 'src.txt'\n"
      "SELECT MIN(a[0] : 2), MIN(src[0] : 2), MIN(dst[0] : 2) STREAM dst FROM src\n"
      "SELECT MIN(c : 2), MIN(src[3] : 2), MIN(scal[3] : 2) STREAM scal FROM src\n"
      "SELECT MIN(a[0]*2 : 2), MIN(mix[0]*2 : 2) STREAM mix FROM src\n");

  ASSERT_EQ(plan.getQuery("dst").windowGroups.size(), 1u);
  EXPECT_EQ(plan.getQuery("dst").windowGroups[0].source, "src");
  EXPECT_EQ(plan.getQuery("dst").windowGroups[0].slot, 0);

  // Pole skalarne stoi za tablica, wiec jego slot plaski to 3 - i wszystkie trzy zapisy
  // musza tam trafic tak samo.
  ASSERT_EQ(plan.getQuery("scal").windowGroups.size(), 1u);
  EXPECT_EQ(plan.getQuery("scal").windowGroups[0].slot, 3);

  // To samo dotyczy sciezki wyrazeniowej: odwolanie wlasna nazwa jest normalizowane w tokenie,
  // wiec rachunki sa identyczne i grupa jest jedna.
  ASSERT_EQ(plan.getQuery("mix").windowGroups.size(), 1u);
  EXPECT_EQ(plan.getQuery("mix").windowGroups[0].source, "src");
}

// Argumentem okna jest wyrazenie, liczone osobno na kazdym rekordzie okna. Podwyrazenie
// WYCHODZI z programu pola do tabeli grup, wiec w polu zostaje sam bezargumentowy lisc.
TEST(xcompiler, window_aggregate_accepts_an_expression_argument) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER[3] STREAM src, 1 FILE 'src.txt'\n"
      "SELECT MIN(a[0]*10 - a[1] : 2), MAX(a[0]*10 - a[1] : 2), SUMC(a[0] : 2) STREAM dst FROM src\n");

  const auto &groups = plan.getQuery("dst").windowGroups;
  // Ten sam rachunek i ta sama szerokosc to JEDNA grupa, tak samo jak dla golego pola.
  ASSERT_EQ(groups.size(), 2u);
  EXPECT_EQ(groups[0].source, "src");
  EXPECT_EQ(groups[0].width, 2);
  EXPECT_FALSE(groups[0].program.empty());
  // Gole pole idzie szybka sciezka: bez programu, z samym numerem slotu.
  EXPECT_TRUE(groups[1].program.empty());
  EXPECT_EQ(groups[1].slot, 0);

  for (const auto &f : plan.getQuery("dst").lSchema) {
    ASSERT_EQ(f.lProgram.size(), 1u) << f.field_.rname;
    const auto cmd = f.lProgram.front().getCommandID();
    EXPECT_TRUE(cmd == WINDOW_MIN || cmd == WINDOW_MAX || cmd == WINDOW_SUM) << f.field_.rname;
  }
}

// Straz przelacznika, bo ten test opisuje KSZTALT planu, a nie wynik: przy
// RDB_OPT_SIMPLIFY_EXPRESSIONS=OFF w grupie zostaje `a*1` i policzy dokladnie to samo.
// Rownosc wartosci w obu konfiguracjach pilnuje it_window_aggregate (strumien `expr1`).
#if RDB_OPT_SIMPLIFY_EXPRESSIONS
// Podwyrazenie okna przechodzi przez upraszczanie wyrazen tak samo jak program pola - mimo ze
// stoi w tabeli grup, a nie w programie. Rachunek zwiniety do samego odczytu pola wraca przy
// okazji na szybka sciezke, wiec `MIN(x*1 : W)` daje DOKLADNIE ten sam plan co `MIN(x : W)`.
TEST(xcompiler, window_subexpression_goes_through_expression_simplification) {
  // covers: compiler.compiler.10~1
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER, b INTEGER STREAM src, 1 FILE 'src.txt'\n"
      "SELECT MIN(a*1 : 2), MAX(a + b + 0 : 2) STREAM dst FROM src\n");

  const auto &groups = plan.getQuery("dst").windowGroups;
  ASSERT_EQ(groups.size(), 2u);

  // `a*1` -> `a`, czyli goly odczyt slotu: program znika, zostaje numer slotu.
  EXPECT_TRUE(groups[0].program.empty());
  EXPECT_EQ(groups[0].slot, 0);

  // `a + b + 0` -> `a + b`: stala neutralna zdjeta, rachunek zostaje rachunkiem.
  ASSERT_EQ(groups[1].program.size(), 3u);
}
#endif

// Rozny rachunek to rozna grupa - inaczej `MIN(a[0]*11:2)` czytalby okno `MIN(a[0]*10:2)`.
TEST(xcompiler, window_aggregates_over_different_expressions_get_different_groups) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER[3] STREAM src, 1 FILE 'src.txt'\n"
      "SELECT MIN(a[0]*10 : 2), MIN(a[0]*11 : 2), MIN(a[0]*10 : 3) STREAM dst FROM src\n");

  EXPECT_EQ(plan.getQuery("dst").windowGroups.size(), 3u);
}

// Typ wartosci wchodzacych do redukcji bierze sie z NAJSZERSZEGO pola, po ktore siega
// wyrazenie - deskryptor zrodla na to pytanie nie odpowie, bo wyrazenie nie jest polem.
TEST(xcompiler, window_over_an_expression_takes_the_widest_field_type) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER, d DOUBLE STREAM src, 1 FILE 'src.txt'\n"
      "SELECT AVG(a + d : 4), AVG(a * 2 : 4) STREAM dst FROM src\n");

  EXPECT_EQ(outputField(plan, "dst", 0).rtype, rdb::DOUBLE);
  EXPECT_EQ(outputField(plan, "dst", 1).rtype, rdb::RATIONAL);
}

// Cztery ksztalty, ktorych ta konstrukcja policzyc nie moze. Kazdy wychodzi kanalem
// `Check result:`, a nie wywroceniem procesu w wykonaniu.
TEST(xcompiler, window_over_an_expression_rejects_what_it_cannot_execute) {
  const std::string declare =
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER, t STRING[8] STREAM src, 1 FILE 'src.txt'\n"
      "DECLARE b INTEGER STREAM other, 1 FILE 'other.txt'\n";

  // Historia zrodla trzyma rekordy, a nie wyniki innego okna nad nimi.
  EXPECT_NE(compileStatus(declare + "SELECT MIN(MAX(a : 2) + 1 : 3) STREAM dst FROM src\n"), "OK");
  // Bez odwolania do pola okno nie ma po czym isc wstecz.
  EXPECT_NE(compileStatus(declare + "SELECT MIN(1 + 2 : 3) STREAM dst FROM src\n"), "OK");
  // Agregaty sa arytmetyczne - takze wtedy, gdy napis wchodzi literalem.
  EXPECT_NE(compileStatus(declare + "SELECT MIN(a + 'x' : 2) STREAM dst FROM src\n"), "OK");
  EXPECT_NE(compileStatus(declare + "SELECT MIN(t + 'x' : 2) STREAM dst FROM src\n"), "OK");
  // Okno czyta historie JEDNEGO strumienia.
  EXPECT_NE(compileStatus(declare + "SELECT MIN(a + b : 2) STREAM dst FROM src+other\n"), "OK");

  // Postac poprawna - zeby powyzsze EXPECT_NE nie przechodzily z powodu literowki w RQL.
  EXPECT_EQ(compileStatus(declare + "SELECT MIN(a * 2 + 1 : 2) STREAM dst FROM src\n"), "OK");
}

// Plan skompilowany jest kompilowany PONOWNIE za kazdym zapytaniem ad hoc: executorsm
// kopiuje zywe drzewo, doklada do niego zapytanie klienta i przepuszcza calosc przez
// caly lancuch (executorsm.cpp, getAdHoc). Przebiegi okna musza wiec byc idempotentne.
//
// Bez tego pierwsze zapytanie ad hoc do planu z oknem zabijalo serwer. Token WINDOW_* niesie
// przed rozwiazaniem szerokosc okna, a po nim indeks grupy - obie postaci to zwykly `int`,
// wiec o etapie rozstrzyga tabela grup zapytania, a nie sam token. Powtorna kompilacja, ktora
// wzielaby indeks za szerokosc, przeliczylaby brzeg od nowa i to wlasnie tu ma sie wywalic.
TEST(xcompiler, window_aggregate_survives_recompilation_of_a_live_plan) {
  const std::string rql =
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER[3] STREAM src, 1/10 FILE 'src.txt'\n"
      "SELECT MIN(a[0] : 4), MAX(a[0] : 4), AVG(a[0] : 6) STREAM dst FROM src\n";

  qTree instance;
  auto [parseResult, keyword, streamName] = parserRQLString(instance, rql);
  ASSERT_EQ(parseResult, "OK");

  compiler firstPass(instance);
  ASSERT_EQ(firstPass.compile(), "OK");

  const auto interval = instance.getQuery("dst").rInterval;
  const auto origin   = instance.getQuery("dst").logicalOrigin;
  const auto latency  = instance.getQuery("dst").startupLatency;
  const auto groups   = instance.getQuery("dst").windowGroups.size();
  ASSERT_EQ(groups, 2u);

  compiler secondPass(instance);
  EXPECT_EQ(secondPass.compile(), "OK");

  // Powtorna kompilacja nie moze ani przeliczyc brzegu od nowa, ani rozmnozyc grup.
  EXPECT_EQ(instance.getQuery("dst").rInterval, interval);
  EXPECT_EQ(instance.getQuery("dst").logicalOrigin, origin);
  EXPECT_EQ(instance.getQuery("dst").startupLatency, latency);
  EXPECT_EQ(instance.getQuery("dst").windowGroups.size(), groups);
}

TEST(xcompiler, window_aggregate_rejects_plans_it_cannot_execute) {
  const std::string declare =
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER, t STRING[8] STREAM src, 1 FILE 'src.txt'\n"
      "DECLARE b INTEGER STREAM other, 1 FILE 'other.txt'\n";

  // Okno czyta historie JEDNEGO strumienia; zlaczenie zadnej historii nie ma.
  EXPECT_NE(compileStatus(declare + "SELECT MIN(a : 2) STREAM dst FROM src+other\n"), "OK");

  // Szerokosc musi byc dodatnia.
  EXPECT_NE(compileStatus(declare + "SELECT MIN(a : 0) STREAM dst FROM src\n"), "OK");

  // Agregaty sa arytmetyczne.
  EXPECT_NE(compileStatus(declare + "SELECT MIN(t : 2) STREAM dst FROM src\n"), "OK");

  // Warunek reguly jest wyliczany poza sciezka pol, wiec okno tam nie siega.
  EXPECT_NE(compileStatus(declare + "SELECT a STREAM dst FROM src\n"
                                    "RULE r ON dst WHEN MIN(a : 2) > 1 DO DUMP -1 TO 1\n"),
            "OK");

  // Postac poprawna - zeby powyzsze EXPECT_NE nie przechodzily z powodu literowki w RQL.
  EXPECT_EQ(compileStatus(declare + "SELECT MIN(a : 2), MAX(a : 3) STREAM dst FROM src\n"), "OK");
}

// Pole wezla pochodnego jest ODWOLANIEM do slotu operandu, a NIE kopia jego rachunku:
// operand jest zmaterializowany, wiec wartosc juz policzyl.
//
// buildOutputSchema() podmieniala tylko PIERWSZY token skopiowanego programu, co jest
// poprawne wylacznie dla programow jednotokenowych. Producent o polu `a+b` przenosil wiec
// do konsumenta ogon swojego rachunku i `SELECT * FROM s>1` konczylo sie komunikatem
// `No field of given name in stream schema ID3`; pole `MIN(a:2)` przenosilo tam token
// WINDOW_*, przez ktory straznik okna odrzucal KAZDY wezel fullscan nad strumieniem
// z oknem - lacznie z substratami, ktore kompilator wystawia sam.
TEST(xcompiler, derived_field_is_a_reference_not_a_copy_of_the_producer_program) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER, b INTEGER STREAM src, 1 FILE 'src.txt'\n"
      "SELECT a+b STREAM s FROM src\n"
      "SELECT * STREAM shifted FROM s>1\n"
      "SELECT MIN(a : 2) STREAM w FROM src\n"
      "SELECT * STREAM wshifted FROM w>1\n");

  for (const char *id : {"shifted", "wshifted"}) {
    const auto &schema = plan.getQuery(id).lSchema;
    ASSERT_EQ(schema.size(), 1u) << id;
    ASSERT_EQ(schema.front().lProgram.size(), 1u) << id;
    EXPECT_EQ(schema.front().lProgram.front().getCommandID(), PUSH_ID) << id;
  }
}

// Typ wyniku okna ustala sie w resolveWindowAggregates(), czyli DUZO pozniej niz schematy
// wezlow pochodnych (expandSchemaWildcards). Kopia zabierala wiec domyslny INTEGER parsera
// i przycinala RATIONAL po cichu: `SELECT * FROM okno>1` dawalo z 17/4 wartosc 4.
//
// `twice` przypina punkt staly: lancuch kopii jest dluzszy niz jeden, a qTree nie jest na tym
// etapie posortowane topologicznie, wiec jeden przebieg by nie wystarczyl.
TEST(xcompiler, window_result_type_reaches_copies_of_the_window_stream) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE a INTEGER STREAM src, 1 FILE 'src.txt'\n"
      "SELECT AVG(a : 4) STREAM w FROM src\n"
      "SELECT * STREAM plain FROM w\n"
      "SELECT * STREAM shifted FROM w>1\n"
      "SELECT * STREAM twice FROM shifted>1\n");

  for (const char *id : {"w", "plain", "shifted", "twice"})
    EXPECT_EQ(outputField(plan, id, 0).rtype, rdb::RATIONAL) << id;
}

// ============================================================================================
// Kontrakt typu wyniku wyrazenia - pozycja 16 w paper-arXiv/debs/done/requested.md.
//
// Typ, dlugosc i krotnosc pola ustala JEDEN przebieg (compiler::inferFieldShapes) z calego
// programu ONP, a nie piec regul lokalnych, z ktorych kazda widziala inny jego fragment.
// Reguly typow same w sobie pilnuje test_expressionShape.cpp; tutaj sprawdzane jest to, czy
// docieraja do PUBLICZNEGO deskryptora i czy przenosza sie przez plan.
// ============================================================================================

// Trzy granice wymienione wprost w pozycji 16. Kazda kompilowala sie czysto i kazda dawala
// deskryptor niezgodny z wartoscia, ktora silnik do niego zapisywal.
TEST(xcompiler, requested16_three_documented_boundaries) {
  // covers: compiler.compiler.6~1
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE d DOUBLE, k INTEGER STREAM source, 1 FILE 'source.txt'\n"
      // 1. Czysty odczyt pola DOUBLE - kopia pola nie zachowywala typu zrodla.
      "SELECT source[0] STREAM b1 FROM source\n"
      // 2. Konwersja w SRODKU wyrazenia - program konczy sie mnozeniem, wiec regula
      //    „ostatni token" jej nie widziala.
      "SELECT to_float('2.5') * 2 STREAM b2 FROM source\n"
      // 3. Rzutowanie nad oknem schowane pod arytmetyka - typ okna nadpisywal INTEGER.
      "SELECT to_integer(AVG(k : 10)) + 1 STREAM b3 FROM source\n");

  EXPECT_EQ(outputField(plan, "b1", 0).rtype, rdb::DOUBLE);
  EXPECT_EQ(outputField(plan, "b1", 0).rlen, static_cast<int>(sizeof(double)));
  EXPECT_EQ(outputField(plan, "b2", 0).rtype, rdb::FLOAT);
  EXPECT_EQ(outputField(plan, "b3", 0).rtype, rdb::INTEGER);
}

// `SELECT *` kopiuje ksztalt PRODUCENTA, slot po slocie. Do 2026-09-11 wpisywal
// `INTEGER` na sztywno, wiec kazdy typ inny niz INTEGER ginal razem z ukladem rekordu:
// `DOUBLE` zajmuje 8 B, wiec zmiana przesuwa takze offsety kolejnych pol.
TEST(xcompiler, fullscan_copies_every_producer_field_shape) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE d DOUBLE, f FLOAT, i INTEGER, u UINT, b BYTE, t STRING[8] STREAM src, 1 FILE 'src.txt'\n"
      "SELECT * STREAM copy FROM src\n");

  const std::vector<rdb::descFld> expected{rdb::DOUBLE, rdb::FLOAT, rdb::INTEGER, rdb::UINT, rdb::BYTE, rdb::STRING};
  for (size_t position = 0; position < expected.size(); ++position)
    EXPECT_EQ(outputField(plan, "copy", static_cast<int>(position)).rtype, expected[position]) << position;

  EXPECT_EQ(outputField(plan, "copy", 5).rlen * outputField(plan, "copy", 5).rarray, 8);

  // Deskryptor wyjscia musi miec te sama szerokosc bajtowa co zrodlo - inaczej offsety pol
  // rozjezdzaja sie z ukladem rekordu, a nie tylko nazwa typu w `.desc`.
  EXPECT_EQ(plan.getQuery("copy").descriptorStorage().getSizeInBytes(),
            plan.getQuery("src").descriptorStorage().getSizeInBytes());
}

// Propagacja przez WSZYSTKIE operatory kopiujace schemat: `>N`, `-`, `#`, `&`, `%` oraz
// strumieniowe `+`. Kazdy z nich przenosi sloty zrodla bez zmiany ich znaczenia, wiec typ
// pola ma przez niego przejsc.
TEST(xcompiler, producer_field_shape_propagates_through_copying_operators) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE d DOUBLE STREAM a, 1 FILE 'a.txt'\n"
      "DECLARE e DOUBLE STREAM b, 1 FILE 'b.txt'\n"
      "SELECT * STREAM shifted FROM a>2\n"
      "SELECT * STREAM decimated FROM a-2\n"
      "SELECT * STREAM hashed FROM a#b\n"
      "SELECT * STREAM leftHalf FROM (a#b)&2\n"
      "SELECT * STREAM rightHalf FROM (a#b)%2\n"
      "SELECT * STREAM joined FROM a+b\n");

  for (const char *id : {"shifted", "decimated", "hashed", "leftHalf", "rightHalf"})
    EXPECT_EQ(outputField(plan, id, 0).rtype, rdb::DOUBLE) << id;

  // Suma strumieni skleja schematy, wiec oba pola maja byc DOUBLE.
  EXPECT_EQ(outputField(plan, "joined", 0).rtype, rdb::DOUBLE);
  EXPECT_EQ(outputField(plan, "joined", 1).rtype, rdb::DOUBLE);
}

// Punkt staly, a nie jeden przebieg: na tym etapie qTree jest posortowane po INTERWALE,
// wiec konsument potrafi stac w wektorze przed swoim producentem. Lancuch ma tu cztery
// ogniwa i jest zapisany w kolejnosci odwrotnej do zaleznosci.
TEST(xcompiler, field_shape_crosses_several_intermediate_streams) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE d DOUBLE STREAM src, 1 FILE 'src.txt'\n"
      "SELECT * STREAM fourth FROM third\n"
      "SELECT * STREAM third FROM second\n"
      "SELECT * STREAM second FROM first\n"
      "SELECT src[0] STREAM first FROM src\n");

  for (const char *id : {"first", "second", "third", "fourth"})
    EXPECT_EQ(outputField(plan, id, 0).rtype, rdb::DOUBLE) << id;
}

// Wezly, ktorych schemat SYNTETYZUJE ich wlasny operator, zostaja nietkniete. Token PUSH_ID
// w programie ich pol jest MIEJSCEM w rekordzie, a nie odczytem pola zrodlowego: reduktor
// daje jedno pole RATIONAL niezaleznie od typu `src[0]`, a `@` - pola typu NAJSZERSZEGO
// z rekordu zrodla. Wnioskowanie z programu dalo by tam ksztalt cicho zly.
TEST(xcompiler, synthesised_schemas_keep_their_own_field_shapes) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE b BYTE STREAM src, 1 FILE 'src.txt'\n"
      "SELECT * STREAM reduced FROM AVG(src)\n"
      "SELECT * STREAM window FROM src@(1,3)\n");

  EXPECT_EQ(outputField(plan, "reduced", 0).rtype, rdb::RATIONAL);
  for (int position = 0; position < 3; ++position)
    EXPECT_EQ(outputField(plan, "window", position).rtype, rdb::BYTE) << position;
}

// Typ wartosci wchodzacych do redukcji okiennej liczy sie z CALEGO programu argumentu,
// a nie z najszerszego pola, po ktore ten program siega. `MIN(to_double(k) : 4)` nad polem
// INTEGER redukuje wartosci DOUBLE, wiec wynik zostaje DOUBLE zamiast isc przez RATIONAL.
TEST(xcompiler, window_argument_type_comes_from_its_whole_program) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE k INTEGER STREAM src, 1 FILE 'src.txt'\n"
      "SELECT MIN(k : 4) STREAM plain FROM src\n"
      "SELECT MIN(to_double(k) : 4) STREAM converted FROM src\n");

  EXPECT_EQ(outputField(plan, "plain", 0).rtype, rdb::RATIONAL);
  EXPECT_EQ(plan.getQuery("plain").windowGroups.at(0).valueType, rdb::RATIONAL);

  EXPECT_EQ(outputField(plan, "converted", 0).rtype, rdb::DOUBLE);
  EXPECT_EQ(plan.getQuery("converted").windowGroups.at(0).valueType, rdb::DOUBLE);
}

// Deklaracja jest UMOWA z plikiem zrodlowym, a nie wynikiem rachunku - analizator jej nie
// dotyka. Takze wtedy, gdy jej pole nosi typ, ktorego zaden SELECT w planie nie uzywa.
TEST(xcompiler, declaration_shapes_are_authoritative) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE d DOUBLE, a INTEGER[3], t STRING[8] STREAM src, 1 FILE 'src.txt'\n"
      "SELECT src[0] STREAM dst FROM src\n");

  EXPECT_EQ(outputField(plan, "src", 0).rtype, rdb::DOUBLE);
  // Tablica zachowuje w DEKLARACJI zapis `T[N]`; splaszczenie dotyczy schematow pochodnych.
  EXPECT_EQ(outputField(plan, "src", 1).rtype, rdb::INTEGER);
  EXPECT_EQ(outputField(plan, "src", 1).rarray, 3);
  EXPECT_EQ(outputField(plan, "src", 2).rtype, rdb::STRING);
  EXPECT_EQ(outputField(plan, "src", 2).rarray, 8);
}

// Element tablicy liczbowej jest JEDNA liczba, wiec krotnosc kopii spada do jednego, a jej
// typ i dlugosc zostaja.
TEST(xcompiler, array_element_read_keeps_type_and_drops_arity) {
  auto plan = compilePlan(
      "SUBSTRAT 'memory'\n"
      "DECLARE a DOUBLE[3] STREAM src, 1 FILE 'src.txt'\n"
      "SELECT src[1] STREAM one FROM src\n");

  EXPECT_EQ(outputField(plan, "one", 0).rtype, rdb::DOUBLE);
  EXPECT_EQ(outputField(plan, "one", 0).rarray, 1);
  EXPECT_EQ(outputField(plan, "one", 0).rlen, static_cast<int>(sizeof(double)));
}

// Ponowna kompilacja ZYWEGO planu nie rusza deskryptorow. Jest to wymog, nie ozdoba:
// executorsm::getAdHoc() kompiluje plan po raz drugi, zeby dolaczyc do niego zapytanie ad hoc,
// wiec przebieg z cala pewnoscia zobaczy zapytania rozwiazane w poprzednim przebiegu -
// z programami juz uproszczonymi i z wypelniona tabela grup okien.
TEST(xcompiler, field_shapes_are_stable_across_a_live_plan_recompilation) {
  qTree live;
  auto [parseResult, keyword, streamName] = parserRQLString(live, R"(
        SUBSTRAT 'memory'
        DECLARE d DOUBLE, k INTEGER STREAM src, 1 FILE 'src.txt'
        SELECT src[0], to_float('2.5')*2, to_integer(AVG(k : 4)) + 1, AVG(k : 4) STREAM dst FROM src
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler liveCompiler(live);
  ASSERT_EQ(liveCompiler.compile(), "OK");

  const auto shapesOf = [](qTree &plan) {
    std::vector<std::tuple<rdb::descFld, int, int>> result;
    for (const auto &f : plan.getQuery("dst").lSchema)
      result.emplace_back(f.field_.rtype, f.field_.rlen, f.field_.rarray);
    return result;
  };
  const auto before = shapesOf(live);
  ASSERT_EQ(before.size(), 4u);
  EXPECT_EQ(std::get<0>(before[0]), rdb::DOUBLE);
  EXPECT_EQ(std::get<0>(before[1]), rdb::FLOAT);
  EXPECT_EQ(std::get<0>(before[2]), rdb::INTEGER);
  EXPECT_EQ(std::get<0>(before[3]), rdb::RATIONAL);

  // Droga ad hoc: skopiowany plan dostaje nowe zapytanie, a zywy kompilator importuje z niego
  // WYLACZNIE nowe identyfikatory i kompiluje calosc ponownie.
  qTree importedPlan                                 = live;
  auto [adHocParseResult, adHocKeyword, adHocStream] = parserRQLString(importedPlan, "SELECT k STREAM ad FROM src");
  ASSERT_EQ(adHocParseResult, "OK");
  compiler importedCompiler(importedPlan);
  ASSERT_EQ(importedCompiler.compile(), "OK");
  ASSERT_FALSE(liveCompiler.importFrom(importedPlan).empty());
  ASSERT_EQ(liveCompiler.compile(), "OK");

  EXPECT_EQ(shapesOf(live), before);
}

// Szerokosc zadeklarowana w `to_string(expr : N)` ma byc wlasnoscia POLA, a nie skutkiem
// ubocznym tego, ktory to raz plan przechodzi przez kompilator.
//
// Zapytanie ad hoc (executorsm::getAdHoc) kompiluje ZYWY plan po raz drugi, a do drugiego
// przebiegu programy pol wchodza juz uproszczone. Do 2026-09-11 regula A zwijala wtedy caly
// program `to_string(42 : 16)` do literalu tekstowego i deklaracja znikala razem z programem:
// pole zwezalo sie z 16 na 2. Artefakt na dysku zostawal nietkniety, ale schemat dziedziczyly
// z planu strumienie dolozone PO tej kompilacji, wiec `SELECT staly_0 ... FROM staly` dostawal
// STRING[2] zamiast STRING[16].
//
// Test obejmuje OBA argumenty: staly, ktory defekt dotykal, i zmienny, ktory byl odporny -
// zeby naprawa nie zamienila jednej asymetrii na druga.
TEST(xcompiler, declared_to_string_width_survives_a_second_compilation) {
  const auto widthOf = [](qTree &plan, const std::string &stream) {
    const auto &schema = plan.getQuery(stream).lSchema;
    EXPECT_EQ(schema.size(), 1u);
    return schema.front().field_.rlen * schema.front().field_.rarray;
  };

  qTree plan;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(plan, R"(
        DECLARE k INTEGER, m INTEGER STREAM src, 1 FILE 'src.txt'
        SELECT to_string(42 : 16) STREAM staly   FROM src
        SELECT to_string(k  : 16) STREAM zmienny FROM src
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler live(plan);
  ASSERT_EQ(live.compile(), "OK");
  EXPECT_EQ(widthOf(plan, "staly"), 16);
  EXPECT_EQ(widthOf(plan, "zmienny"), 16);

  // Drugi przebieg po tym samym drzewie - dokladnie to, co robi getAdHoc().
  ASSERT_EQ(live.compile(), "OK");
  EXPECT_EQ(widthOf(plan, "staly"), 16) << "zadeklarowana szerokosc przepadla przy drugiej kompilacji";
  EXPECT_EQ(widthOf(plan, "zmienny"), 16);

  // I trzeci, bo zapytan ad hoc moze byc wiecej niz jedno.
  ASSERT_EQ(live.compile(), "OK");
  EXPECT_EQ(widthOf(plan, "staly"), 16);
}

// `SELECT avg STREAM o FROM AVG(src)` wyglada naturalnie, ale `avg` nie jest tam polem:
// gramatyka wpuszcza `agregator` do wyrazenia skalarnego przez `term : agregator # ExpAgg`,
// a listener dokleja ten sam token STREAM_AVG, ktory w klauzuli FROM jest OPERATOREM.
// W programie pola nie wykona go zadna maszyna - do 2026-09-11 `-c` przechodzilo, a wykonanie
// konczylo sie komunikatem `Unsupported token in expressionEvaluator` przy zerze rekordow.
// Kanal `Check result:` zamyka ten wzorzec w kompilacji i nazywa obejscie.
TEST(xcompiler, rejects_a_stream_reducer_used_as_a_field_reference) {
  // covers: compiler.compiler.2~1
  for (const auto &[reducer, spelling] :
       std::vector<std::pair<std::string, std::string>>{{"AVG", "avg"}, {"MIN", "min"}, {"MAX", "max"}, {"SUMC", "sumc"}}) {
    qTree plan;
    auto [parseResult, firstKeyword, streamName] = parserRQLString(plan, std::format(R"(
        DECLARE a DOUBLE, b DOUBLE STREAM src, 1 FILE 'src.txt'
        SELECT {} STREAM o FROM {}(src)
      )",
                                                                                     spelling, reducer));
    ASSERT_EQ(parseResult, "OK") << reducer;

    compiler instance(plan);
    const auto result = instance.compile();
    EXPECT_NE(result, "OK") << reducer << " przeszlo kompilacje, a nie ma czego wykonac";
    EXPECT_NE(result.find(reducer), std::string::npos) << "komunikat nie nazywa reduktora: " << result;
    EXPECT_NE(result.find("Materialize"), std::string::npos) << "komunikat nie podaje obejscia: " << result;
  }
}

// Kontrola pozytywna do powyzszego: obie postaci, ktore DZIALAJA, maja dzialac dalej. Bramka
// siega po token STREAM_* w programie POLA, a pola syntetyzowane nad reduktorem przez
// buildOutputSchema() niosa PUSH_ID - gdyby bramka byla szersza, zabralaby oba te zapisy.
//
// Dalsze obliczenie zapisane jest jako `m[0]*2`, a nie `Sqrt(m[0])`: `Sqrt` nad RATIONAL ma
// wlasna bramke (patrz rejects_sqrt_over_a_rational_value), wiec mieszanie obu restrykcji
// w jednym tescie nie powiedzialoby, ktora z nich zadziala.
TEST(xcompiler, keeps_the_working_ways_of_reading_a_stream_reducer) {
  qTree fullScan;
  auto [scanParse, scanKeyword, scanStream] = parserRQLString(fullScan, R"(
        DECLARE a INTEGER, b INTEGER STREAM src, 1 FILE 'src.txt'
        SELECT * STREAM o FROM AVG(src)
      )");
  ASSERT_EQ(scanParse, "OK");
  compiler scanCompiler(fullScan);
  ASSERT_EQ(scanCompiler.compile(), "OK");
  ASSERT_EQ(fullScan.getQuery("o").lSchema.size(), 1u);
  EXPECT_EQ(fullScan.getQuery("o").lSchema.front().field_.rtype, rdb::RATIONAL);

  qTree materialized;
  auto [matParse, matKeyword, matStream] = parserRQLString(materialized, R"(
        DECLARE a INTEGER, b INTEGER STREAM src, 1 FILE 'src.txt'
        SELECT * STREAM m FROM AVG(src)
        SELECT m[0]*2 STREAM o FROM m
      )");
  ASSERT_EQ(matParse, "OK");
  compiler matCompiler(materialized);
  ASSERT_EQ(matCompiler.compile(), "OK");
  ASSERT_EQ(materialized.getQuery("o").lSchema.size(), 1u);
  EXPECT_EQ(materialized.getQuery("o").lSchema.front().field_.rtype, rdb::RATIONAL);
}

// `Sqrt` nad RATIONAL jest ZABLOKOWANY w kompilatorze.
//
// Powod nie jest kosmetyczny: callFun() liczy przez double i rzutuje z powrotem na typ
// argumentu, a droga powrotna do RATIONAL rationalizuje z tolerancja 1e-6. Daje to ogromne
// mianowniki, ktore po dwoch mnozeniach przepelniaja `boost::rational<int>` PO CICHU -
// `Sqrt(x)*Sqrt(x)*Sqrt(x)` nad `2/1` dawalo -4,247 zamiast +2,828, ze zlym znakiem.
// Zla wartosc bez bledu jest gorsza niz odmowa kompilacji.
TEST(xcompiler, rejects_sqrt_over_a_rational_value) {
  qTree plan;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(plan, R"(
        DECLARE a INTEGER, b INTEGER STREAM src, 1 FILE 'src.txt'
        SELECT * STREAM m FROM AVG(src)
        SELECT Sqrt(m[0]) STREAM o FROM m
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler instance(plan);
  const auto result = instance.compile();
  EXPECT_NE(result, "OK") << "Sqrt nad RATIONAL przeszlo kompilacje";
  EXPECT_NE(result.find("Sqrt"), std::string::npos) << result;
  EXPECT_NE(result.find("to_double"), std::string::npos) << "komunikat nie podaje obejscia: " << result;
}

// Warunek reguly wykonuje ten sam expressionEvaluator, a inferFieldShapes() go nie oglada
// (zawezony zakres + `q.lSchema` zamiast `q.lRules`), wiec bramke pilnuje osobny przebieg
// compiler::checkRuleConditionShapes(). Bez niego RULE bylo droga naokolo.
TEST(xcompiler, rejects_sqrt_over_a_rational_value_in_a_rule_condition) {
  qTree plan;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(plan, R"(
        DECLARE a INTEGER, b INTEGER STREAM src, 1 FILE 'src.txt'
        SELECT * STREAM m FROM AVG(src)
        RULE r1 ON m WHEN Sqrt(m[0]) > 1 DO DUMP -5 TO 5
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler instance(plan);
  const auto result = instance.compile();
  EXPECT_NE(result, "OK") << "Sqrt nad RATIONAL w warunku reguly przeszlo kompilacje";
  EXPECT_NE(result.find("rule condition"), std::string::npos) << result;
}

// Zrodla reduktorow w testach bramki sa CALKOWITE, bo tylko nad nimi redukcja daje RATIONAL
// (reductionResultField). Do 2026-09-14 testy braly zrodlo DOUBLE i trafialy w RATIONAL wylacznie
// dzieki temu, ze buildOutputSchema() wpisywal go na sztywno - nad DOUBLE wynik jest DOUBLE
// i `Sqrt` jest tam poprawny.
//
// Ten wpis to warunek reguly nad JAWNA lista pol reduktora. Warunek czyta pole WYJSCIOWE, a do
// 2026-09-14 jawna lista nad reduktorem zostawala przy INTEGER z parsera - `Sqrt(m[0])` przechodzilo
// bramke, choc w rekordzie lezy obciety wynik redukcji RATIONAL.
TEST(xcompiler, rejects_sqrt_in_a_rule_over_an_explicit_reducer_field) {
  qTree plan;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(plan, R"(
        DECLARE a INTEGER, b INTEGER STREAM src, 1 FILE 'src.txt'
        SELECT m[0] STREAM m FROM AVG(src)
        RULE r1 ON m WHEN Sqrt(m[0]) > 1 DO DUMP -5 TO 5
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler instance(plan);
  const auto result = instance.compile();
  EXPECT_NE(result, "OK") << "Sqrt nad polem reduktora w warunku reguly przeszlo kompilacje";
  EXPECT_NE(result.find("rule condition"), std::string::npos) << result;
  ASSERT_EQ(plan.getQuery("m").lSchema.size(), 1u);
  EXPECT_EQ(plan.getQuery("m").lSchema.front().field_.rtype, rdb::RATIONAL);
}

// Kontrole pozytywne: bramka ma siegac WYLACZNIE po pare (Sqrt, RATIONAL).
//
// Jawne `to_double` jest obejsciem, ktore podaje komunikat, wiec musi dzialac; `Sqrt` nad
// typami liczbowymi nie byl nigdy zagrozony, bo ich droga powrotna nie rationalizuje;
// a funkcje zaokraglajace nad RATIONAL sa bezpieczne - zmierzone: `Floor`/`Ceil`/`round`/
// `trunc` nad `2/1` daja mianownik 1, wiec nie ma czemu przepelnic.
TEST(xcompiler, keeps_sqrt_where_it_was_never_unsafe) {
  qTree plan;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(plan, R"(
        DECLARE d DOUBLE, k INTEGER STREAM src, 1 FILE 'src.txt'
        DECLARE i INTEGER STREAM isrc, 1 FILE 'isrc.txt'
        SELECT * STREAM m FROM AVG(isrc)
        SELECT Sqrt(to_double(m[0])) STREAM viaDouble FROM m
        SELECT Sqrt(d) STREAM overDouble  FROM src
        SELECT Sqrt(k) STREAM overInteger FROM src
        SELECT Floor(m[0]) STREAM roundedDown FROM m
        SELECT trunc(m[0]) STREAM truncated  FROM m
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler instance(plan);
  ASSERT_EQ(instance.compile(), "OK");

  // Obejscie podane w komunikacie naprawde daje DOUBLE, a nie RATIONAL.
  ASSERT_EQ(plan.getQuery("viaDouble").lSchema.size(), 1u);
  EXPECT_EQ(plan.getQuery("viaDouble").lSchema.front().field_.rtype, rdb::DOUBLE);
}

// Bramka nad RATIONAL obejmuje siedem funkcji o niewymiernej przeciwdziedzinie, z dwoch
// roznych powodow.
//
// `tan`, `log` i `log2` dziela z `Sqrt` DEFEKT: licza przez callFun(), ktore rzutuje wynik
// z powrotem na typ argumentu, a powrot do RATIONAL rationalizuje z ogromnym mianownikiem
// (zmierzone: log(2/1) daje 2731/3940) i po cichu przepelnia sie w dalszym rachunku.
//
// `sin`, `cos` i `exp` dziela z `Sqrt` tylko bramke. Ich droga powrotna nie istnieje -
// callRealFun() konczy na DOUBLE - wiec `cos(m[0])` policzyloby sie z pelna dokladnoscia.
// Ich odrzucenie jest decyzja o kontrakcie jezyka (2026-09-12): jedna regula „funkcja
// niewymierna nad RATIONAL wymaga jawnego to_double" zamiast listy wyjatkow, ktora
// uzytkownik musialby pamietac.
TEST(xcompiler, rejects_irrational_functions_over_a_rational_value) {
  for (const char *call : {"sin(m[0])", "cos(m[0])", "exp(m[0])", "tan(m[0])", "log(m[0])", "log2(m[0])"}) {
    qTree plan;
    auto [parseResult, firstKeyword, streamName] = parserRQLString(plan, std::format(R"(
        DECLARE a INTEGER, b INTEGER STREAM src, 1 FILE 'src.txt'
        SELECT * STREAM m FROM AVG(src)
        SELECT {} STREAM o FROM m
      )",
                                                                                     call));
    ASSERT_EQ(parseResult, "OK") << call;

    compiler instance(plan);
    const auto result = instance.compile();
    EXPECT_NE(result, "OK") << call << " nad RATIONAL przeszlo kompilacje";
    EXPECT_NE(result.find("to_double"), std::string::npos) << "komunikat nie podaje obejscia: " << result;
  }
}

// Warunek reguly idzie osobnym przebiegiem (checkRuleConditionShapes), wiec poszerzenie
// bramki musi go objac razem z SELECT - inaczej RULE zostaje droga naokolo, tak jak bylo
// dla samego `Sqrt`.
TEST(xcompiler, rejects_irrational_functions_over_a_rational_value_in_a_rule_condition) {
  for (const char *call : {"sin(m[0])", "cos(m[0])", "exp(m[0])", "tan(m[0])", "log(m[0])", "log2(m[0])"}) {
    qTree plan;
    auto [parseResult, firstKeyword, streamName] = parserRQLString(plan, std::format(R"(
        DECLARE a INTEGER, b INTEGER STREAM src, 1 FILE 'src.txt'
        SELECT * STREAM m FROM AVG(src)
        RULE r1 ON m WHEN {} > 1 DO DUMP -5 TO 5
      )",
                                                                                     call));
    ASSERT_EQ(parseResult, "OK") << call;

    compiler instance(plan);
    const auto result = instance.compile();
    EXPECT_NE(result, "OK") << call << " nad RATIONAL w warunku reguly przeszlo kompilacje";
    EXPECT_NE(result.find("rule condition"), std::string::npos) << result;
  }
}

// Kontrola pozytywna: poza para (funkcja niewymierna, RATIONAL) nic sie nie zmienia, a typem
// wyniku jest DOUBLE takze nad argumentem calkowitym - to jest cala tresc kontraktu
// sin/cos/exp w deskryptorze.
TEST(xcompiler, irrational_functions_yield_double_over_inexact_and_integer_arguments) {
  qTree plan;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(plan, R"(
        DECLARE d DOUBLE, k INTEGER STREAM src, 1 FILE 'src.txt'
        DECLARE i INTEGER STREAM isrc, 1 FILE 'isrc.txt'
        SELECT * STREAM m FROM AVG(isrc)
        SELECT sin(to_double(m[0])) STREAM viaDouble    FROM m
        SELECT cos(d)               STREAM overDouble   FROM src
        SELECT exp(k)               STREAM overInteger  FROM src
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler instance(plan);
  ASSERT_EQ(instance.compile(), "OK");

  for (const char *stream : {"viaDouble", "overDouble", "overInteger"}) {
    ASSERT_EQ(plan.getQuery(stream).lSchema.size(), 1u) << stream;
    EXPECT_EQ(plan.getQuery(stream).lSchema.front().field_.rtype, rdb::DOUBLE) << stream;
  }
}

// Poszerzenie bramki o `tan`, `log` i `log2` NIE MOZE ruszyc ich typu wyniku: nad INTEGER
// nadal wracaja na INTEGER, bo nadal ida przez callFun(). Gdyby ktos zalatwil je przy okazji
// tak jak sin/cos/exp, zmienilby typ pola w `.desc` - czyli format artefaktu, ktory ma wlasna
// droge przez bramki H9/H10. Ten test jest zapadka na taka zmiane zrobiona mimochodem.
TEST(xcompiler, gating_tan_log_log2_leaves_their_result_type_alone) {
  qTree plan;
  auto [parseResult, firstKeyword, streamName] = parserRQLString(plan, R"(
        DECLARE d DOUBLE, k INTEGER STREAM src, 1 FILE 'src.txt'
        SELECT tan(k)  STREAM tanOverInteger  FROM src
        SELECT log(k)  STREAM logOverInteger  FROM src
        SELECT log2(k) STREAM log2OverInteger FROM src
        SELECT log(d)  STREAM logOverDouble   FROM src
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler instance(plan);
  ASSERT_EQ(instance.compile(), "OK");

  for (const char *stream : {"tanOverInteger", "logOverInteger", "log2OverInteger"}) {
    ASSERT_EQ(plan.getQuery(stream).lSchema.size(), 1u) << stream;
    EXPECT_EQ(plan.getQuery(stream).lSchema.front().field_.rtype, rdb::INTEGER) << stream;
  }
  EXPECT_EQ(plan.getQuery("logOverDouble").lSchema.front().field_.rtype, rdb::DOUBLE);
}

// Domyslnosc ma dac ten sam plan co jawne VOLATILE, takze dla okien,
// wspoldzielonych obliczen i instancji generatora. Obie drogi wczytywania.
TEST(xcompiler, default_volatile_matches_explicit_plan) {
  for (const bool splitLines : {false, true}) {
    qTree explicitPlan, defaultPlan;
    const auto source = [](bool defaults) {
      const std::string suffix = defaults ? "\n" : " VOLATILE\n";
      return std::string(defaults ? "DEFAULT VOLATILE\n" : "SUBSTRAT 'memory'\n") +
             "DECLARE a INTEGER[4] STREAM src, 1 FILE 'a.txt'\n" + "SELECT src[0]*2 STREAM calc FROM src" + suffix +
             "SELECT calc[0] STREAM out FROM SUMC(calc@(1,3))" + (defaults ? " PERSISTENT\n" : "\n") +
             "SELECT src[0]*src[0] STREAM sq1 FROM src" + suffix + "SELECT src[0]*src[0] STREAM sq2 FROM src" + suffix +
             "SELECT src[$]+1 STREAM family[2] FROM src" + suffix;
    };
    const auto parse = [splitLines](qTree &plan, const std::string &text) {
      return splitLines ? parsePlanText(plan, text).status : std::get<0>(parserRQLString(plan, text));
    };
    ASSERT_EQ(parse(explicitPlan, source(false)), "OK");
    ASSERT_EQ(parse(defaultPlan, source(true)), "OK");
    ASSERT_EQ(compiler(explicitPlan).compile(), "OK");
    ASSERT_EQ(compiler(defaultPlan).compile(), "OK");
    EXPECT_EQ(planStreamNames(defaultPlan), planStreamNames(explicitPlan));
    auto defaultCapacities  = defaultPlan.maxCapacity;
    auto explicitCapacities = explicitPlan.maxCapacity;
    std::erase_if(defaultCapacities, [](const auto &entry) { return entry.first.starts_with(":"); });
    std::erase_if(explicitCapacities, [](const auto &entry) { return entry.first.starts_with(":"); });
    EXPECT_EQ(defaultCapacities, explicitCapacities);
    for (auto &q : explicitPlan) {
      if (q.isCompilerDirective()) continue;
      auto &actual = defaultPlan.getQuery(q.id);
      EXPECT_EQ(actual.policy, q.policy) << q.id;
      EXPECT_EQ(actual.storage_policy, q.storage_policy) << q.id;
      EXPECT_EQ(actual.rInterval, q.rInterval) << q.id;
      EXPECT_EQ(actual.logicalOrigin, q.logicalOrigin) << q.id;
      EXPECT_EQ(actual.startupLatency, q.startupLatency) << q.id;
      std::ostringstream expectedDesc, actualDesc;
      expectedDesc << q.descriptorStorage();
      actualDesc << actual.descriptorStorage();
      EXPECT_EQ(actualDesc.str(), expectedDesc.str()) << q.id;
    }
    EXPECT_GT(defaultPlan.maxCapacity.at("calc"), 1);
    EXPECT_EQ(defaultPlan.getQuery("out").policy.first, "DEFAULT");
    EXPECT_EQ(defaultPlan.getQuery("src").policy.first, "DEFAULT");
  }
}

TEST(xparser, explicit_storage_overrides_default_without_leaking_to_next_select) {
  qTree plan;
  ASSERT_EQ(std::get<0>(parserRQLString(plan, R"(
    default volatile
    DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'
    SELECT * STREAM mem FROM src STORAGE MEMORY
    SELECT * STREAM disk FROM src persistent
    SELECT * STREAM normal FROM src STORAGE DEFAULT
    SELECT * STREAM lower FROM src STORAGE default
    SELECT * STREAM tmp FROM src
    SELECT * STREAM explicit_tmp FROM src VOLATILE STORAGE DEFAULT
  )")),
            "OK");
  EXPECT_EQ(plan.getQuery("mem").storage_policy, "MEMORY");
  for (const auto *id : {"disk", "normal", "lower"}) {
    EXPECT_EQ(plan.getQuery(id).policy.first, "DEFAULT");
    EXPECT_EQ(plan.getQuery(id).storage_policy, "DEFAULT");
  }
  EXPECT_EQ(plan.getQuery("tmp").policy.first, "MEMORY");
  EXPECT_EQ(plan.getQuery("explicit_tmp").policy.first, "MEMORY");
}

// `STORAGE MEMORY` to pierscien w RAM o pojemnosci max(RETENTION, potrzeba planu). Do 2026-09-27 bez
// RETENTION magazyn nie mial granicy (memoryFile z no_retention rosl o rekord na takt), a z `RETENTION n`
// deskryptor dostawal TYPE DEFAULT i dane szly na dysk.
TEST(xcompiler, storage_memory_is_a_bounded_ring_in_memory) {
  qTree plan;
  ASSERT_EQ(std::get<0>(parserRQLString(plan, R"(
    DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'
    SELECT src[0] STREAM bare FROM src STORAGE MEMORY
    SELECT src[0] STREAM kept FROM src RETENTION 5 STORAGE MEMORY
    SELECT src[0] STREAM needed FROM src RETENTION 5 STORAGE MEMORY
    SELECT needed[0] STREAM late FROM needed>9
    SELECT src[0] STREAM wide FROM src RETENTION 20 STORAGE MEMORY
    SELECT wide[0] STREAM near FROM wide>2
  )")),
            "OK");
  ASSERT_EQ(compiler(plan).compile(), "OK");
  auto ring = [&plan](const std::string &id) { return plan.getQuery(id).descriptorStorage().storagePolicy(); };

  EXPECT_EQ(ring("bare"), std::make_pair(std::string("MEMORY"), size_t{1}));
  EXPECT_EQ(ring("kept"), std::make_pair(std::string("MEMORY"), size_t{5}));
  // Potrzeba planu wieksza od RETENTION wygrywa, mniejsza nie skraca RETENTION.
  EXPECT_EQ(ring("needed").first, "MEMORY");
  EXPECT_EQ(ring("needed").second, static_cast<size_t>(plan.maxCapacity.at("needed")));
  EXPECT_GT(ring("needed").second, size_t{5});
  EXPECT_EQ(ring("wide"), std::make_pair(std::string("MEMORY"), size_t{20}));
}

// D7: samo `RETENTION n` to rozmiar pierscienia MEMORY. Na magazynie plikowym zostawialo polityke
// ("DEFAULT", n), a z niej TYPE DEFAULT w .desc - bez retencji i wbrew STORAGE z planu. Teraz blad planu
// z podpowiedzia postaci dwuargumentowej; MEMORY, VOLATILE i odziedziczone DEFAULT VOLATILE bez zmian.
TEST(xparser, retention_without_segments_on_disk_storage_is_a_plan_error) {
  const std::string source = "DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'\n";
  for (const auto *select : {"SELECT src[0] STREAM out FROM src RETENTION 5",  //
                             "SELECT src[0] STREAM out FROM src RETENTION 5 STORAGE DIRECT",
                             "SELECT src[0] STREAM out FROM src RETENTION 5 STORAGE DEFAULT",
                             "SELECT src[0] STREAM out FROM src RETENTION 5 STORAGE POSIX",
                             "SELECT src[0] STREAM out FROM src RETENTION 5 STORAGE GENERIC"}) {
    const auto [parseResult, diagnostics] = parseCapturingStderr(source + select);
    EXPECT_TRUE(parseResult.contains("RETENTION 5 on stream out")) << select << '\n' << parseResult;
    EXPECT_TRUE(parseResult.contains("RETENTION 5 <segments>")) << select << '\n' << parseResult;
  }
  // PERSISTENT wylacza odziedziczona ulotnosc, wiec magazyn jest plikowy.
  const auto [persistent, persistentDiagnostics] =
      parseCapturingStderr("DEFAULT VOLATILE\n" + source + "SELECT src[0] STREAM out FROM src RETENTION 5 PERSISTENT");
  EXPECT_TRUE(persistent.contains("RETENTION 5 <segments>")) << persistent;

  for (const auto *memory :
       {"SELECT src[0] STREAM out FROM src RETENTION 5 STORAGE MEMORY", "SELECT src[0] STREAM out FROM src RETENTION 5 VOLATILE",
        "SELECT src[0] STREAM out FROM src RETENTION 5 2 STORAGE DIRECT"}) {
    qTree plan;
    EXPECT_EQ(std::get<0>(parserRQLString(plan, source + memory)), "OK") << memory;
  }
  qTree inherited;
  EXPECT_EQ(
      std::get<0>(parserRQLString(inherited, "DEFAULT VOLATILE\n" + source + "SELECT src[0] STREAM out FROM src RETENTION 5")),
      "OK");
}

// P4: segmenty na dysku przy magazynie w pamieci. memoryFile czyta tylko RETMEMORY, wiec `RETENTION c s`
// przy STORAGE MEMORY i przy VOLATILE (jawnym i odziedziczonym) bylo ignorowane bez slowa. Teraz blad
// planu z dwiema drogami wyjscia: pierscien albo dysk - ta druga zalezy od tego, co trzyma strumien w RAM.
TEST(xparser, retention_segments_on_memory_storage_are_a_plan_error) {
  const std::string source = "DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'\n";
  const std::vector<std::pair<std::string, std::string>> cases{
      {source + "SELECT src[0] STREAM out FROM src RETENTION 5 2 STORAGE MEMORY",
       "but STORAGE MEMORY keeps the stream in memory: write RETENTION 5 for a MEMORY ring, or use STORAGE DEFAULT or DIRECT"},
      {source + "SELECT src[0] STREAM out FROM src RETENTION 5 2 VOLATILE",
       "but VOLATILE keeps the stream in memory: write RETENTION 5 for a MEMORY ring, or drop VOLATILE"},
      {"DEFAULT VOLATILE\n" + source + "SELECT src[0] STREAM out FROM src RETENTION 5 2",
       "but DEFAULT VOLATILE keeps the stream in memory: write RETENTION 5 for a MEMORY ring, or add PERSISTENT"},
  };
  for (const auto &[rql, reason] : cases) {
    const auto [parseResult, diagnostics] = parseCapturingStderr(rql);
    EXPECT_TRUE(parseResult.contains("RETENTION 5 2 on stream out sets segments on disk, " + reason)) << rql << '\n'
                                                                                                      << parseResult;
  }
  qTree persistent;
  EXPECT_EQ(std::get<0>(parserRQLString(
                persistent, "DEFAULT VOLATILE\n" + source + "SELECT src[0] STREAM out FROM src RETENTION 5 2 PERSISTENT")),
            "OK");
}

// P4, lustro: samo `RETENTION n` przy VOLATILE jest rozmiarem pierscienia, jak przy STORAGE MEMORY -
// do 2026-09-27 VOLATILE nadpisywal je jedynka. Wieksza potrzeba planu nadal wygrywa.
TEST(xcompiler, volatile_retention_sets_the_ring_size) {
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "DEFAULT VOLATILE\n"
                          "DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'\n"
                          "SELECT src[0] STREAM kept FROM src RETENTION 7 VOLATILE\n"
                          "SELECT src[0] STREAM inherited FROM src RETENTION 7\n"
                          "SELECT src[0] STREAM needed FROM src RETENTION 3 VOLATILE\n"
                          "SELECT needed[0] STREAM late FROM needed>9\n"
                          "SELECT src[0] STREAM bare FROM src VOLATILE\n")
                .status,
            "OK");
  ASSERT_EQ(compiler(plan).compile(), "OK");
  auto ring = [&plan](const std::string &id) { return plan.getQuery(id).descriptorStorage().storagePolicy(); };
  EXPECT_EQ(ring("kept"), std::make_pair(std::string("MEMORY"), size_t{7}));
  EXPECT_EQ(ring("inherited"), std::make_pair(std::string("MEMORY"), size_t{7}));
  EXPECT_EQ(ring("needed").second, static_cast<size_t>(plan.maxCapacity.at("needed")));
  EXPECT_GT(ring("needed").second, size_t{3});
  EXPECT_EQ(ring("bare"), std::make_pair(std::string("MEMORY"), size_t{1}));
}

// D7, czesc druga: polityka "DEFAULT" typu nie wybiera, wiec TYPE w .desc bierze STORAGE z planu,
// niezaleznie od tego, czy parser taka polityke jeszcze przepusci. Typ wybrany przez polityke -
// VOLATILE (udokumentowane pierwszenstwo nad STORAGE) i profil SUBSTRAT - zostaje.
TEST(xcompiler, default_policy_does_not_override_explicit_storage) {
  query direct;
  direct.lProgram       = {token(PUSH_STREAM, std::string("src"))};
  direct.policy         = std::make_pair("DEFAULT", 5);
  direct.storage_policy = "DIRECT";
  EXPECT_EQ(direct.storageType(), "DIRECT");
  EXPECT_EQ(direct.descriptorStorage().storagePolicy().first, "DIRECT");

  qTree plan;
  ASSERT_EQ(std::get<0>(parserRQLString(plan, R"(
    SUBSTRAT 'direct'
    DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'
    SELECT src[0] STREAM segmented FROM src RETENTION 5 2 STORAGE DIRECT
    SELECT src[0] STREAM tmp FROM src VOLATILE STORAGE DIRECT
    SELECT src[0] STREAM out FROM SUMC(src@(1,3))
  )")),
            "OK");
  ASSERT_EQ(compiler(plan).compile(), "OK");
  EXPECT_EQ(plan.getQuery("segmented").storageType(), "DIRECT");
  EXPECT_EQ(plan.getQuery("segmented").descriptorStorage().retention().segments, 2U);
  EXPECT_EQ(plan.getQuery("segmented").descriptorStorage().retention().capacity, 5U);
  EXPECT_EQ(plan.getQuery("tmp").storageType(), "MEMORY");
  bool found = false;
  for (auto &q : plan) {
    if (!q.isSubstrat) continue;
    found = true;
    EXPECT_EQ(q.storageType(), "DIRECT") << q.id;
    EXPECT_EQ(q.descriptorStorage().storagePolicy().first, "DIRECT") << q.id;
  }
  EXPECT_TRUE(found);
}

// groupFile tuz po rotacji trzyma (segments-1) * capacity + 1 rekordow. Konsument siegajacy glebiej
// czytal skasowany segment i konczyl dzialajacy serwer FatalError-em w storage::read. `mid>6` czyta
// 7 rekordow: granica jest ostra, sprawdzona biegiem silnika po obu stronach.
TEST(xcompiler, disk_retention_must_cover_the_history_the_plan_reads) {
  const auto compileWith = [](const std::string &retention) {
    qTree plan;
    EXPECT_EQ(std::get<0>(parserRQLString(plan,
                                          "DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'\n"
                                          "SELECT src[0] STREAM mid FROM src RETENTION " +
                                              retention +
                                              " STORAGE DIRECT\n"
                                              "SELECT mid[0] STREAM late FROM mid>6 VOLATILE\n")),
              "OK");
    return compiler(plan).compile();
  };
  for (const auto *enough : {"3 3", "1 7", "7 2", "4 0"})
    EXPECT_EQ(compileWith(enough), "OK") << enough;
  EXPECT_EQ(compileWith("2 3"),
            "Stream 'mid' keeps only 5 record(s) on disk under RETENTION 2 3, but the plan reads 7 record(s) back from it");
  EXPECT_EQ(compileWith("1 6"),
            "Stream 'mid' keeps only 6 record(s) on disk under RETENTION 1 6, but the plan reads 7 record(s) back from it");
  EXPECT_EQ(compileWith("7 1"),
            "Stream 'mid' keeps only 1 record(s) on disk under RETENTION 7 1, but the plan reads 7 record(s) back from it");
}

// D8: `[storage] default_retention` dostaja strumienie DEFAULT/DIRECT bez RETENTION, takze posrednie.
// Jawne RETENTION, MEMORY i magazyny bez retencji (POSIX...) zostaja jak byly; te ostatnie, razem ze
// wszystkim, co nadal nie ma granicy, wymienia unboundedDiskStreams().
TEST(xcompiler, default_retention_bounds_disk_streams_without_retention) {
  // covers: compiler.compiler.8~1, compiler.compiler.14~1
  const std::string rql  = R"(
    DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'
    SELECT src[0] STREAM plain FROM src
    SELECT src[0] STREAM straight FROM src STORAGE DIRECT
    SELECT src[0] STREAM own FROM src RETENTION 7 3
    SELECT src[0] STREAM every FROM src RETENTION 7 0
    SELECT src[0] STREAM mem FROM src STORAGE MEMORY
    SELECT src[0] STREAM raw FROM src STORAGE POSIX
    SELECT src[0] STREAM out FROM SUMC(src@(1,3)) VOLATILE
  )";
  const auto retentionOf = [](qTree &plan, const std::string &id) {
    const auto r = plan.getQuery(id).descriptorStorage().retention();
    return std::make_pair(r.capacity, r.segments);
  };
  using list = std::vector<std::pair<std::string, std::string>>;

  qTree bare;
  ASSERT_EQ(std::get<0>(parserRQLString(bare, rql)), "OK");
  compiler bareCompiler(bare);
  ASSERT_EQ(bareCompiler.compile(), "OK");
  list expected{{"plain", "no RETENTION"},
                {"straight", "no RETENTION"},
                {"every", "RETENTION 7 0 keeps every segment"},
                {"raw", "STORAGE POSIX has no retention"}};
  for (const auto &q : bare)
    if (q.isSubstrat) expected.emplace_back(q.id, "intermediate stream, no RETENTION");
  ASSERT_GT(expected.size(), 4U);  // SUMC(src@(1,3)) daje wezel posredni na dysku
  auto unbounded = bareCompiler.unboundedDiskStreams();
  std::ranges::sort(unbounded);
  std::ranges::sort(expected);
  EXPECT_EQ(unbounded, expected);

  qTree bounded;
  ASSERT_EQ(std::get<0>(parserRQLString(bounded, rql)), "OK");
  compiler boundedCompiler(bounded);
  boundedCompiler.setDefaultRetention({.segments = 4, .capacity = 100});
  ASSERT_EQ(boundedCompiler.compile(), "OK");
  const auto fromConfig = std::make_pair(std::size_t{100}, std::size_t{4});
  EXPECT_EQ(retentionOf(bounded, "plain"), fromConfig);
  EXPECT_EQ(retentionOf(bounded, "straight"), fromConfig);
  EXPECT_EQ(retentionOf(bounded, "own"), std::make_pair(std::size_t{7}, std::size_t{3}));
  EXPECT_EQ(retentionOf(bounded, "every"), std::make_pair(std::size_t{7}, std::size_t{0}));
  EXPECT_TRUE(bounded.getQuery("mem").descriptorStorage().retention().noRetention());
  EXPECT_TRUE(bounded.getQuery("raw").descriptorStorage().retention().noRetention());
  for (const auto &q : bounded)
    if (q.isSubstrat) EXPECT_EQ(retentionOf(bounded, q.id), fromConfig) << q.id;
  auto stillUnbounded = boundedCompiler.unboundedDiskStreams();
  std::ranges::sort(stillUnbounded);
  EXPECT_EQ(stillUnbounded, (list{{"every", "RETENTION 7 0 keeps every segment"}, {"raw", "STORAGE POSIX has no retention"}}));
}

// Retencja z konfiguracji przechodzi te sama kontrole glebokosci co jawna - klucz TOML nie moze
// zamienic poprawnego planu w FatalError dzialajacego serwera.
TEST(xcompiler, default_retention_too_small_for_the_plan_is_a_compilation_error) {
  // covers: compiler.compiler.8~1
  qTree plan;
  ASSERT_EQ(std::get<0>(parserRQLString(plan,
                                        "DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'\n"
                                        "SELECT src[0] STREAM mid FROM src\n"
                                        "SELECT mid[0] STREAM late FROM mid>6 VOLATILE\n")),
            "OK");
  compiler cm(plan);
  cm.setDefaultRetention({.segments = 3, .capacity = 2});
  EXPECT_EQ(cm.compile(),
            "Stream 'mid' keeps only 5 record(s) on disk under [storage] default_retention = [2, 3], but the plan reads 7 "
            "record(s) back from it");
}

TEST(xcompiler, explicit_substrate_profile_overrides_default_in_either_header_order) {
  for (const auto *header : {"DEFAULT VOLATILE\nSUBSTRAT 'default'\n", "SUBSTRAT 'DEFAULT'\nDEFAULT VOLATILE\n"}) {
    qTree plan;
    ASSERT_EQ(parsePlanText(plan, std::string(header) + "DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'\n"
                                                        "SELECT src[0] STREAM out FROM SUMC(src@(1,3))\n")
                  .status,
              "OK");
    ASSERT_EQ(compiler(plan).compile(), "OK");
    bool found = false;
    for (const auto &q : plan) {
      if (!q.isSubstrat) continue;
      found = true;
      EXPECT_EQ(q.policy.first, "DEFAULT");
    }
    EXPECT_TRUE(found);
    EXPECT_EQ(plan.getQuery("out").policy.first, "MEMORY");
  }
}

TEST(xparser, rejects_misplaced_duplicate_or_conflicting_persistence) {
  for (const auto *source :
       {"DEFAULT VOLATILE\nDEFAULT VOLATILE\n", "DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'\nDEFAULT VOLATILE\n",
        "DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'\nSELECT * STREAM dst FROM src VOLATILE PERSISTENT\n",
        "DECLARE a INTEGER STREAM src, 1 FILE 'a.txt'\nSELECT * STREAM dst FROM src PERSISTENT STORAGE MEMORY\n"}) {
    qTree plan;
    testing::internal::CaptureStderr();
    const auto result = parsePlanText(plan, source).status;
    testing::internal::GetCapturedStderr();
    EXPECT_NE(result, "OK") << source;
  }
}

// Rodzaj zrodla deklarowanego wynika ze slowa kluczowego, nigdy ze sciezki (#346). Nazwy dobrane
// tak, zeby dawna heurystyka `.txt` dala odwrotny wynik: `bytes.txt` jest binarny, `values.dat`
// tekstowy, a DEVICE z nazwa `.txt` dalej jest urzadzeniem.
TEST(xparser, declare_source_kind_comes_from_the_keyword) {
  struct Case {
    std::string declaration;
    sourceKind kind;
    std::string storageType;
  };
  for (const auto &[declaration, kind, storageType] : std::vector<Case>{
           {"BINFILE 'bytes.txt'", sourceKind::binFile, "BINFILE"},
           {"binfile 'bytes.txt'", sourceKind::binFile, "BINFILE"},
           {"TEXTFILE 'values.dat'", sourceKind::textFile, "TEXTSOURCE"},
           {"textfile 'values.dat'", sourceKind::textFile, "TEXTSOURCE"},
           {"BFILE 'bytes.txt'", sourceKind::binFile, "BINFILE"},
           {"bfile 'bytes.txt'", sourceKind::binFile, "BINFILE"},
           {"TFILE 'values.dat'", sourceKind::textFile, "TEXTSOURCE"},
           {"tfile 'values.dat'", sourceKind::textFile, "TEXTSOURCE"},
           {"DEVICE '/tmp/feed.txt'", sourceKind::device, "DEVICE"},
           {"device 'sensor'", sourceKind::device, "DEVICE"},
       }) {
    qTree plan;
    ASSERT_EQ(std::get<0>(parserRQLString(plan, "DECLARE a INTEGER STREAM src, 1 " + declaration)), "OK") << declaration;
    auto &src = plan.getQuery("src");
    EXPECT_EQ(src.kind, kind) << declaration;
    EXPECT_FALSE(src.isDeprecatedFile) << declaration;
    EXPECT_EQ(src.descriptorStorage().storagePolicy().first, storageType) << declaration;
  }
}

// Skrot typu INT (2026-12-05) tylko wielkimi literami - `int` i `Int` zostaja skrotem funkcji
// to_integer (test conversion_aliases_are_canonicalized_in_token).
TEST(xparser, declare_int_is_short_for_integer) {
  qTree plan;
  ASSERT_EQ(std::get<0>(parserRQLString(plan, "DECLARE a INT, b INTEGER STREAM src, 1 BFILE 'bytes.bin'")), "OK");
  for (const auto &f : plan.getQuery("src").lSchema)
    EXPECT_EQ(f.field_.rtype, rdb::INTEGER) << f.field_.rname;
}

// Zamrozona regula przestarzalego `FILE` (#346). Wiersze tabeli ze zgloszenia, w tym te, ktore
// dawna heurystyka rozstrzygala nieoczywiscie: `.txt` w srodku sciezki i wielkie litery.
TEST(xparser, deprecated_file_resolves_by_the_frozen_rule) {
  for (const auto &[path, kind] : std::vector<std::pair<std::string, sourceKind>>{
           {"x.txt", sourceKind::textFile},
           {"X.TXT", sourceKind::textFile},
           {"/x.txt.d/rec", sourceKind::textFile},
           {"/dev/x.txt", sourceKind::textFile},
           {"data.dat", sourceKind::binFile},
           {"rec205", sourceKind::binFile},
           {"/tmp/feed.fifo", sourceKind::binFile},
           {"dev/urandom", sourceKind::binFile},
           {"/dev/urandom", sourceKind::device},
           {"/dev/serial/by-id/usb", sourceKind::device},
       }) {
    qTree plan;
    ASSERT_EQ(std::get<0>(parserRQLString(plan, "DECLARE a INTEGER STREAM src, 1 FILE '" + path + "'")), "OK") << path;
    EXPECT_EQ(plan.getQuery("src").kind, kind) << path;
    EXPECT_TRUE(plan.getQuery("src").isDeprecatedFile) << path;
  }
}

// DEVICE to zrodlo zywe: HOLD gromadzilby zaleglosc, a DISPOSABLE kasowalby sciezke urzadzenia
// (#346, R6). ONESHOT jest dozwolony od #347 - wyczerpaniem jest pierwszy EOF po danych. Forma
// przestarzala rozstrzygnieta na DEVICE odrzuca HOLD i DISPOSABLE. Pliki biora wszystkie trzy,
// w dowolnym polaczeniu.
TEST(xparser, device_refuses_the_options_of_recorded_files) {
  for (const auto &[rql, reason] : std::vector<std::pair<std::string, std::string>>{
           {"DECLARE a BYTE STREAM s, 1 DEVICE '/dev/urandom' DISPOSABLE", "DECLARE s: DEVICE does not take DISPOSABLE"},
           {"DECLARE a BYTE STREAM s, 1 DEVICE '/dev/urandom' HOLD", "DECLARE s: DEVICE does not take HOLD"},
           {"DECLARE a BYTE STREAM s, 1 FILE '/dev/urandom' HOLD",
            "DECLARE s: FILE '/dev/urandom' resolves as DEVICE, which does not take HOLD"},
           {"DECLARE a BYTE STREAM s, 1 FILE '/dev/urandom' DISPOSABLE",
            "DECLARE s: FILE '/dev/urandom' resolves as DEVICE, which does not take DISPOSABLE"},
           {"DECLARE a BYTE STREAM s, 1 BINFILE ''", "BINFILE of stream s requires a non-empty file name"},
       }) {
    const auto [parseResult, diagnostics] = parseCapturingStderr(rql);
    EXPECT_TRUE(parseResult.contains(reason)) << rql << '\n' << parseResult;
    EXPECT_TRUE(diagnostics.contains(reason)) << rql << '\n' << diagnostics;
  }

  qTree plan;
  ASSERT_EQ(std::get<0>(parserRQLString(plan, "DECLARE a BYTE STREAM legacy, 1 FILE '/dev/urandom' ONESHOT")), "OK");
  EXPECT_FALSE(plan.getQuery("legacy").isLoop);
  EXPECT_TRUE(plan.getQuery("legacy").isOneShot);
  ASSERT_EQ(std::get<0>(parserRQLString(plan, "DECLARE a BYTE STREAM live, 1 DEVICE '/dev/urandom' TIMEOUT 0 ONESHOT")), "OK");
  EXPECT_TRUE(plan.getQuery("live").isOneShot);
  for (const auto *keyword : {"BINFILE 'a.bin'", "TEXTFILE 'a.txt'"}) {
    qTree files;
    ASSERT_EQ(
        std::get<0>(parserRQLString(files, std::string("DECLARE a BYTE STREAM f, 1 ") + keyword + " DISPOSABLE ONESHOT HOLD")),
        "OK")
        << keyword;
    const auto &f = files.getQuery("f");
    EXPECT_TRUE(f.isDisposable && f.isOneShot && f.isHold) << keyword;
  }
}

// LOOP (#659): zrodlo zawijane takze przy --until-eof. Wyklucza ONESHOT, a DEVICE nigdy nie przewija,
// wiec go nie przyjmuje. LOOP jest slowem zastrzezonym, jak ONESHOT i HOLD.
TEST(xparser, loop_option_of_recorded_files) {
  for (const auto *keyword : {"BINFILE 'a.bin'", "TEXTFILE 'a.txt'", "binfile 'a.bin'"}) {
    qTree plan;
    ASSERT_EQ(std::get<0>(parserRQLString(plan, std::string("DECLARE a BYTE STREAM f, 1 ") + keyword + " DISPOSABLE loop HOLD")),
              "OK")
        << keyword;
    const auto &f = plan.getQuery("f");
    EXPECT_TRUE(f.isLoop && f.isDisposable && f.isHold && !f.isOneShot) << keyword;
  }
  for (const auto &[rql, reason] : std::vector<std::pair<std::string, std::string>>{
           {"DECLARE a BYTE STREAM s, 1 TEXTFILE 'a.txt' ONESHOT LOOP", "DECLARE s: LOOP and ONESHOT exclude each other"},
           {"DECLARE a BYTE STREAM s, 1 DEVICE '/dev/zero' LOOP",
            "DECLARE s: DEVICE does not take LOOP; a live source never rewinds"},
           {"DECLARE a BYTE STREAM s, 1 FILE '/dev/zero' LOOP",
            "DECLARE s: FILE '/dev/zero' resolves as DEVICE, which does not take LOOP; a live source never rewinds"},
       }) {
    const auto [parseResult, diagnostics] = parseCapturingStderr(rql);
    EXPECT_TRUE(parseResult.contains(reason)) << rql << '\n' << parseResult;
    EXPECT_TRUE(diagnostics.contains(reason)) << rql << '\n' << diagnostics;
  }
  for (const char *rql :
       {"DECLARE v INTEGER STREAM loop, 1 BINFILE 'a.bin'", "DECLARE LOOP INTEGER STREAM s, 1 BINFILE 'a.bin'"}) {
    const auto [parseResult, diagnostics] = parseCapturingStderr(rql);
    EXPECT_TRUE(parseResult.contains("expecting ID")) << rql << '\n' << parseResult;
  }
}

// Klauzula TIMEOUT (#347) ma postac rational_se, jak interwal: ulamek, liczba z kropka albo calkowita.
// Brak klauzuli i jawne 0 to dwa rozne stany - jawne 0 wylacza dodatnia wartosc z retractor.toml.
// Wartosc TIMEOUT nie moze trafic do interwalu deklaracji: przebiegi rational_se pisza do wspolnego
// rationalResult i odrzucaja zero, a TIMEOUT 0 jest legalne. query::reset() kasuje klauzule, wiec
// nastepna deklaracja jej nie dziedziczy.
TEST(xparser, device_timeout_clause) {
  using rational = boost::rational<int>;
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "DECLARE a BYTE STREAM fast, 1/50 DEVICE '/dev/zero' TIMEOUT 0.01\n"
                          "DECLARE a BYTE STREAM frac, 1/50 DEVICE '/dev/zero' TIMEOUT 1/100\n"
                          "DECLARE a BYTE STREAM zeroed, 0.5 DEVICE '/dev/zero' TIMEOUT 0\n"
                          "DECLARE a BYTE STREAM whole, 2 device '/dev/zero' timeout 3\n"
                          "DECLARE a BYTE STREAM bare, 1 DEVICE '/dev/zero'\n")
                .status,
            "OK");
  EXPECT_EQ(plan.getQuery("fast").timeoutSeconds, std::optional<rational>(rational(1, 100)));
  EXPECT_EQ(plan.getQuery("fast").rInterval, rational(1, 50));
  EXPECT_EQ(plan.getQuery("frac").timeoutSeconds, std::optional<rational>(rational(1, 100)));
  EXPECT_EQ(plan.getQuery("frac").rInterval, rational(1, 50));
  EXPECT_EQ(plan.getQuery("zeroed").timeoutSeconds, std::optional<rational>(rational(0)));
  EXPECT_EQ(plan.getQuery("zeroed").rInterval, rational(1, 2));
  EXPECT_EQ(plan.getQuery("whole").timeoutSeconds, std::optional<rational>(rational(3)));
  EXPECT_EQ(plan.getQuery("whole").rInterval, rational(2));
  EXPECT_FALSE(plan.getQuery("bare").timeoutSeconds.has_value());
}

// Wartosc ujemna nie jest sentinelem "czekaj bez konca". TIMEOUT ma sens tylko przy DEVICE; forma
// przestarzala nie bierze klauzul wcale, takze gdy jej sciezka wybiera DEVICE, wiec odmowa podpowiada
// jawne slowo.
TEST(xparser, device_timeout_refusals) {
  for (const auto &[rql, reason] : std::vector<std::pair<std::string, std::string>>{
           {"DECLARE a BYTE STREAM s, 1 DEVICE '/dev/zero' TIMEOUT -1", "DECLARE s: TIMEOUT -1 must not be negative"},
           {"DECLARE a BYTE STREAM s, 1 DEVICE '/dev/zero' TIMEOUT -0.5", "DECLARE s: TIMEOUT -0.5 must not be negative"},
           {"DECLARE a BYTE STREAM s, 1 DEVICE '/dev/zero' TIMEOUT -1/2", "DECLARE s: TIMEOUT -1/2 must not be negative"},
           {"DECLARE a BYTE STREAM s, 1 DEVICE '/dev/zero' TIMEOUT 1/0", "fraction 1/0 has a zero denominator"},
           {"DECLARE a BYTE STREAM s, 1 DEVICE '/dev/zero' TIMEOUT 0.0000001", "numeric literal 0.0000001 is out of range"},
           {"DECLARE a BYTE STREAM s, 1 DEVICE '/dev/zero' TIMEOUT 86401", "DECLARE s: TIMEOUT 86401 exceeds the limit 86400 s"},
           {"DECLARE a BYTE STREAM s, 1 BINFILE 'a.bin' TIMEOUT 0.1",
            "DECLARE s: BINFILE does not take TIMEOUT; TIMEOUT applies to DEVICE"},
           {"DECLARE a BYTE STREAM s, 1 TEXTFILE 'a.txt' TIMEOUT 0",
            "DECLARE s: TEXTFILE does not take TIMEOUT; TIMEOUT applies to DEVICE"},
           {"DECLARE a BYTE STREAM s, 1 FILE '/dev/urandom' TIMEOUT 0.1",
            "DECLARE s: deprecated FILE does not take TIMEOUT; declare the source with DEVICE '/dev/urandom'"},
           {"DECLARE a BYTE STREAM s, 1 FILE 'a.bin' TIMEOUT 0.1",
            "DECLARE s: deprecated FILE does not take TIMEOUT; declare the source with DEVICE 'a.bin'"},
       }) {
    const auto [parseResult, diagnostics] = parseCapturingStderr(rql);
    EXPECT_TRUE(parseResult.contains(reason)) << rql << '\n' << parseResult;
    EXPECT_TRUE(diagnostics.contains(reason)) << rql << '\n' << diagnostics;
  }
  // TIMEOUT stal sie slowem zastrzezonym - jak ONESHOT i HOLD.
  for (const char *rql :
       {"DECLARE v INTEGER STREAM timeout, 1 BINFILE 'a.bin'", "DECLARE TIMEOUT INTEGER STREAM s, 1 BINFILE 'a.bin'"}) {
    const auto [parseResult, diagnostics] = parseCapturingStderr(rql);
    EXPECT_TRUE(parseResult.contains("expecting ID")) << rql << '\n' << parseResult;
  }
}

// Pierwszenstwo terminu DEVICE: tryb bez zegara > jawna klauzula (takze 0) > `[sources] timeout_s` > 0.
TEST(xparser, effective_device_timeout_precedence) {
  query explicitZero;
  explicitZero.timeoutSeconds = boost::rational<int>(0);
  query explicitHalf;
  explicitHalf.timeoutSeconds = boost::rational<int>(1, 2);
  const query bare;

  const auto check = [](const deviceTimeout &timeout, double seconds, std::string_view origin) {
    EXPECT_EQ(timeout.seconds, seconds);
    EXPECT_EQ(timeout.origin, origin);
  };
  check(effectiveDeviceTimeout(explicitZero, 0.3, false), 0.0, "RQL");
  check(effectiveDeviceTimeout(explicitHalf, 0.3, false), 0.5, "RQL");
  check(effectiveDeviceTimeout(bare, 0.3, false), 0.3, "config");
  check(effectiveDeviceTimeout(bare, std::nullopt, false), 0.0, "default");
  check(effectiveDeviceTimeout(explicitHalf, 0.3, true), 0.0, "no-clock");
  check(effectiveDeviceTimeout(bare, 0.3, true), 0.0, "no-clock");
}

// BINFILE, TEXTFILE i DEVICE sa tokenami leksera przed ID, wiec - jak MIN i MAX - zaden strumien
// nie moze sie tak nazywac. TEXTSOURCE wypadl z TYPE_PROFILE i jest znow zwykla nazwa.
TEST(xparser, source_keywords_are_reserved_stream_names) {
  for (const char *rql : {
           "DECLARE v INTEGER STREAM binfile, 1 FILE 'a.txt'",
           "DECLARE v INTEGER STREAM TEXTFILE, 1 FILE 'a.txt'",
           "DECLARE v INTEGER STREAM device, 1 FILE 'a.txt'",
       }) {
    const auto [parseResult, diagnostics] = parseCapturingStderr(rql);
    EXPECT_TRUE(parseResult.contains("expecting ID")) << rql << '\n' << parseResult;
  }
  qTree plan;
  EXPECT_EQ(std::get<0>(parserRQLString(plan, "DECLARE v INTEGER STREAM textsource, 1 FILE 'a.txt'")), "OK");
}

// Profile wyjscia SELECT to tylko profile zapisywalne (#346, R1). `STORAGE DEVICE` kompilowal sie
// i konczyl proces przy pierwszym zapisie, `SUBSTRAT 'device'` i `SUBSTRAT 'foo'` przechodzily
// `-c` i padaly w wykonaniu. Wartosc `:STORAGE` jest katalogiem, wiec katalog `device` zostaje legalny.
TEST(xparser, storage_profiles_are_only_writable_profiles) {
  const std::string source = "DECLARE a INTEGER STREAM core0, 1 FILE 'a.txt'\n";
  // Odmowa nazywa strumien i profile. Do poprawki parser konczyl SELECT przed STORAGE i zglaszal
  // "expecting {STRING_PROFILE, STRING}", bo reszte bral za dyrektywe `STORAGE 'katalog'`.
  for (const auto *profile : {"DEVICE", "device", "TEXTSOURCE", "textsource", "BINFILE", "TEXTFILE"}) {
    qTree plan;
    testing::internal::CaptureStderr();
    const std::string status =
        parsePlanText(plan, source + "SELECT core0[0] STREAM dst FROM core0 STORAGE " + profile + "\n").status;
    testing::internal::GetCapturedStderr();
    EXPECT_TRUE(status.contains(std::string("STORAGE ") + profile +
                                " of stream dst is not a storage profile but a source kind of DECLARE"))
        << status;
  }
  // `Direct` nie jest pisownia profilu - slowa kluczowe maja dwie pisownie, a ID nie staje sie profilem przez toupper.
  for (const auto *profile : {"foo", "Direct"}) {
    qTree plan;
    testing::internal::CaptureStderr();
    const std::string status =
        parsePlanText(plan, source + "SELECT core0[0] STREAM dst FROM core0 STORAGE " + profile + "\n").status;
    testing::internal::GetCapturedStderr();
    EXPECT_TRUE(
        status.contains(std::string("STORAGE ") + profile +
                        " of stream dst is not a storage profile; use DEFAULT, MEMORY, DIRECT, POSIX, POSIXSHD or GENERIC"))
        << status;
  }
  for (const auto *profile : {"memory", "DEFAULT", "direct", "POSIX", "posixshd", "GENERIC"}) {
    qTree plan;
    EXPECT_EQ(parsePlanText(plan, source + "SELECT core0[0] STREAM dst FROM core0 STORAGE " + profile + "\n").status, "OK")
        << profile;
  }
  for (const auto *profile : {"device", "TEXTSOURCE", "foo"}) {
    const auto [parseResult, diagnostics] = parseCapturingStderr(std::string("SUBSTRAT '") + profile + "'");
    EXPECT_TRUE(parseResult.contains(std::string("SUBSTRAT '") + profile + "' is not a storage profile")) << parseResult;
  }
  for (const auto *profile : {"memory", "DEFAULT", "direct", "POSIX", "posixshd", "Generic"}) {
    qTree plan;
    EXPECT_EQ(std::get<0>(parserRQLString(plan, std::string("SUBSTRAT '") + profile + "'")), "OK") << profile;
  }
  qTree plan;
  EXPECT_EQ(std::get<0>(parserRQLString(plan, "STORAGE 'device'")), "OK");
}

TEST(xparser, query_reset_clears_the_source_kind) {
  qTree plan;
  ASSERT_EQ(parsePlanText(plan, "\nDECLARE a INTEGER STREAM src, 1 FILE 'a.txt'\n").status, "OK");
  query q = plan.getQuery("src");
  ASSERT_TRUE(q.isDeprecatedFile);
  ASSERT_EQ(q.declarationLine, 2U);
  q.reset();
  EXPECT_EQ(q.kind, sourceKind::none);
  EXPECT_FALSE(q.isDeprecatedFile);
  EXPECT_EQ(q.declarationLine, 0U);
}

TEST(xcompiler, resolution_gate_includes_directives_and_names_the_first_missing_node_and_pass) {
  // covers: compiler.require-resolved-for-every-node.1~1, compiler.require-resolved-for-every-node.2~1
  qTree plan;
  plan.push_back(query(0, ":STORAGE"));
  plan.push_back(query(1, "src"));
  plan.push_back(query(1, "consumer"));
  EXPECT_EQ(requireResolvedForEveryNode(plan, {{"src", 0}}, "origin-pass", "origin"),
            "internal compiler error: origin-pass: unresolved origin for ':STORAGE'");
  EXPECT_EQ(requireResolvedForEveryNode(plan, {{":STORAGE", 0}}, "tail-pass", "tail"),
            "internal compiler error: tail-pass: unresolved tail for 'src'");
  EXPECT_EQ(requireResolvedForEveryNode(plan, {{":STORAGE", 0}, {"src", 0}, {"consumer", 3}}, "pass", "tail"), "OK");
}

TEST(xcompiler, import_returns_only_new_non_directive_nodes_and_reset_forgets_previous_plan) {
  // covers: compiler.compiler.12~1, compiler.compiler.13~1
  qTree live;
  ASSERT_EQ(std::get<0>(parserRQLString(live, "DECLARE a INTEGER STREAM src, 1 BINFILE 'src.bin'")), "OK");
  compiler compiling(live);
  ASSERT_EQ(compiling.compile(), "OK");
  qTree addition;
  ASSERT_EQ(
      std::get<0>(parserRQLString(
          addition, "STORAGE 'other'\nDECLARE a INTEGER STREAM src, 1 BINFILE 'src.bin'\nSELECT a+2 STREAM extra FROM src")),
      "OK");
  EXPECT_EQ(compiling.importFrom(addition), (std::vector<std::string>{"extra"}));
  EXPECT_FALSE(live.exists(":STORAGE"));
  ASSERT_EQ(compiling.compile(), "OK");
  EXPECT_TRUE(compiling.importFrom(addition).empty());
  live.clear();
  compiling.reset();
  ASSERT_EQ(std::get<0>(parserRQLString(
                live, "DECLARE b DOUBLE STREAM fresh, 1/2 BINFILE 'fresh.bin'\nSELECT b STREAM result FROM fresh")),
            "OK");
  ASSERT_EQ(compiling.compile(), "OK");
  EXPECT_FALSE(live.exists("src"));
  EXPECT_FALSE(live.exists("extra"));
  EXPECT_EQ(live["result"].rInterval, boost::rational<int>(1, 2));
  EXPECT_EQ(live["result"].lSchema.front().field_.rtype, rdb::DOUBLE);
  EXPECT_FALSE(live.maxCapacity.contains("src"));
  EXPECT_EQ(live["result"].getDepStream(), (std::vector<std::string>{"fresh"}));
}

TEST(xcompiler, compiled_plan_places_every_producer_before_its_consumers) {
  // covers: compiler.compiler.9~1
  qTree plan;
  ASSERT_EQ(std::get<0>(parserRQLString(plan,
                                        "DECLARE x INTEGER STREAM a, 1 BINFILE 'a.bin'\n"
                                        "DECLARE x INTEGER STREAM b, 2 BINFILE 'b.bin'\n"
                                        "SELECT a[0]+b[0] STREAM sum FROM a+b\n"
                                        "SELECT b[0]+a[0] STREAM twin FROM b+a\n"
                                        "SELECT * STREAM matched FROM (a>2)#(b>1)\n"
                                        "SELECT a[0]*1+0 STREAM simple FROM a\n")),
            "OK");
  ASSERT_EQ(compiler(plan).compile(), "OK");
  std::set<std::string> available;
  for (auto &node : plan) {
    for (const auto &dependency : node.getDepStream())
      EXPECT_TRUE(available.contains(dependency)) << node.id << " <- " << dependency;
    available.insert(node.id);
  }
}

TEST(xcompiler, missing_from_source_and_non_positive_agse_step_are_refused_after_generator_expansion) {
  // covers: compiler.compiler.3~1
  qTree missing;
  ASSERT_EQ(std::get<0>(parserRQLString(missing, "SELECT * STREAM dst FROM missing")), "OK");
  EXPECT_EQ(compiler(missing).compile(), "Stream 'dst' reads from 'missing', which is not defined in the plan");
  // Kontrola stoi przed wydzieleniem substratow: po nim brak nazwalby substrat, nie strumien autora.
  qTree wide;
  ASSERT_EQ(std::get<0>(parserRQLString(
                wide, "DECLARE a INTEGER STREAM src, 1 BINFILE 'src.bin'\nSELECT * STREAM dst FROM (src+missing)>1")),
            "OK");
  EXPECT_EQ(compiler(wide).compile(), "Stream 'dst' reads from 'missing', which is not defined in the plan");
  for (const int step : {-1, 0}) {
    qTree plan;
    ASSERT_EQ(std::get<0>(parserRQLString(
                  plan, "DECLARE a INTEGER STREAM src, 1 BINFILE 'src.bin'\nSELECT * STREAM dst FROM src@(1,3)")),
              "OK");
    plan["dst"].lProgram.back() = token(STREAM_AGSE, std::pair{step, 3});
    EXPECT_EQ(compiler(plan).compile(),
              "Stream 'dst' has an AGSE step of " + std::to_string(step) + "; the step in @(step,window) must be > 0");
  }
}

// --- LET i ?NAZWA (#440, etap A): stale rozwiazuje parser, kompilator dostaje liczby -----------

namespace {

/// Naglowek planow LET: dwa pola liczbowe i napis, ktorego dlugosc tez bywa stala.
constexpr const char *kLetHeader = "DECLARE a INTEGER, b INTEGER, t STRING[8] STREAM s, 1 TEXTFILE 'in.txt'";

/// Odcisk SKOMPILOWANEGO planu: programy i schematy pol, rozmiary, generatory, latencje, retencja,
/// okna rekordowe i reguly. Para literaly/LET ma dac ten sam odcisk (D4) - wtedy LET znika przed
/// wykonaniem, bo do kompilatora nie dochodzi nic poza liczbami.
std::string letPlanFingerprint(const std::string &rql) {
  qTree plan;
  const PlanSource loaded = parsePlanText(plan, rql);
  if (loaded.status != "OK") return "parse: " + loaded.status;
  if (const auto status = compiler(plan).compile(); status != "OK") return "compile: " + status;
  std::ostringstream os;
  // Wydruk tokenu nie niesie typu wartosci (INTEGER 2 i FLOAT 2.0 to oba `2`) i obcina liczby
  // zmiennoprzecinkowe do 6 cyfr - stala dziesietna musi dac ten sam typ i te same bity co literal.
  os << std::setprecision(std::numeric_limits<double>::max_digits10);
  const auto types = [&os](const std::list<token> &program) {
    os << "|types:";
    for (const auto &t : program)
      os << t.getVT().index() << ",";
  };
  for (auto &q : plan) {
    types(q.lProgram);
    for (const auto &f : q.lSchema)
      types(f.lProgram);
    for (const auto &r : q.lRules)
      types(r.condition);
    os << "|timeout:" << q.timeoutSeconds.value_or(boost::rational<int>(-1));
    os << q << "|gen:" << q.generatorSize << "|lat:" << q.startupLatency << "|origin:" << q.logicalOrigin
       << "|policy:" << q.policy.first << "," << q.policy.second << "|retention:" << q.retention.segments << ","
       << q.retention.capacity << "|storage:" << q.storage_policy;
    for (const auto &f : q.lSchema)
      os << "|fld:" << f.field_.rname << "," << f.field_.rlen << "," << f.field_.rarray << ","
         << static_cast<int>(f.field_.rtype);
    for (const auto &g : q.windowGroups) {
      os << "|win:" << g.source << "," << g.slot << "," << g.width;
      for (const auto &t : g.program)
        os << "," << t;
    }
    for (const auto &r : q.lRules) {
      os << "|rule:" << r.name << "," << static_cast<int>(r.action) << "," << r.dumpRange.first << "," << r.dumpRange.second
         << "," << r.dump_retention << "," << r.systemCommand;
      for (const auto &t : r.condition)
        os << "," << t;
    }
    os << '\n';
  }
  return os.str();
}

std::string letPlanStatus(const std::string &rql) {
  qTree plan;
  return parsePlanText(plan, rql).status;
}

}  // namespace

TEST(xparser, let_constants_compile_to_the_literal_plan) {
  // covers: rqlparser.parser-rql-string.10~1, plansource.parse-plan-text.5~1
  const std::string header(kLetHeader);
  // {plan z literalami, plan z LET} - po jednej parze na kazde miejsce etapu A, plus mieszanie
  // literalow ze stalymi, jedna stala w wielu instrukcjach i wielkosc liter w nazwach.
  const std::vector<std::pair<std::string, std::string>> pairs = {
      {header + "\nSELECT * STREAM o FROM s@(3, -4)\nSELECT * STREAM p FROM s@(2, -5)\nSELECT * STREAM q FROM s@(2, 5)",
       "LET STEP = 3\nLET WIDTH = 4\nLET NEGW = -5\n" + header +
           "\nSELECT * STREAM o FROM s@(?STEP, -?WIDTH)\nSELECT * STREAM p FROM s@(2, ?NEGW)\n"
           "SELECT * STREAM q FROM s@(2, -?NEGW)"},
      {header + "\nSELECT s[0], s[1] STREAM o FROM s",
       "LET SIGNAL = 0\n" + header + "\nSELECT s[?SIGNAL], s[1] STREAM o FROM s"},
      {header + "\nSELECT s[1-$] STREAM o[2] FROM s\nSELECT o$1[0] STREAM p FROM o[1]",
       "LET LAST = 1\nLET FAMILY = 2\n" + header +
           "\nSELECT s[?LAST-$] STREAM o[?FAMILY] FROM s\nSELECT o$1[0] STREAM p FROM o[?LAST]"},
      {header + "\nSELECT * STREAM o FROM s",
       "LET WIDTH = 8\n" + std::string(kLetHeader).replace(header.find("STRING[8]"), 9, "STRING[?WIDTH]") +
           "\nSELECT * STREAM o FROM s"},
      {header + "\nSELECT * STREAM o FROM s > 2", "LET SHIFT = 2\n" + header + "\nSELECT * STREAM o FROM s > ?SHIFT"},
      {header + "\nSELECT AVG(s[0] : 3), to_string(s[1] : 6) STREAM o FROM s",
       "LET HISTORY = 3\nLET TEXT = 6\n" + header + "\nSELECT AVG(s[0] : ?HISTORY), to_string(s[1] : ?TEXT) STREAM o FROM s"},
      {header + "\nSELECT * STREAM o FROM s RETENTION 10 2\nSELECT * STREAM p FROM s RETENTION 4 VOLATILE",
       "LET CAPACITY = 10\nLET SEGMENTS = 2\nLET RING = 4\n" + header +
           "\nSELECT * STREAM o FROM s RETENTION ?CAPACITY ?SEGMENTS\nSELECT * STREAM p FROM s RETENTION ?RING VOLATILE"},
      {header + "\nSELECT * STREAM o FROM s\nRULE r ON o WHEN o[0] >= 5 DO DUMP -1 TO 2 RETENTION 3\n"
                "RULE q ON o WHEN o[0] >= 6 DO DUMP 1 TO 3",
       "LET BACK = 1\nLET AHEAD = 2\nLET KEEP = 3\nLET BEFORE = -1\n" + header +
           "\nSELECT * STREAM o FROM s\nRULE r ON o WHEN o[0] >= 5 DO DUMP -?BACK TO ?AHEAD RETENTION ?KEEP\n"
           "RULE q ON o WHEN o[0] >= 6 DO DUMP -?BEFORE TO ?KEEP"},
      {header + "\nSELECT s[0] STREAM o FROM s@(2, 4)\nSELECT o[0] STREAM p FROM o > 2\nSELECT AVG(p[0] : 2) STREAM q FROM p",
       "LET N = 2\n" + header +
           "\nSELECT s[0] STREAM o FROM s@(?N, 4)\nSELECT o[0] STREAM p FROM o > ?N\n"
           "SELECT AVG(p[0] : ?N) STREAM q FROM p"},
      {header + "\nSELECT s[0], s[1] STREAM o FROM s",
       "LET x = 0\nLET X = 1\n" + header + "\nSELECT s[?x], s[?X] STREAM o FROM s"},
  };
  for (const auto &[literal, named] : pairs) {
    SCOPED_TRACE(named);
    const std::string expected = letPlanFingerprint(literal);
    ASSERT_EQ(expected.find("parse:"), std::string::npos) << expected;
    ASSERT_EQ(expected.find("compile:"), std::string::npos) << expected;
    const std::string actual = letPlanFingerprint(named);
    EXPECT_EQ(actual, expected);
    EXPECT_EQ(actual.find('?'), std::string::npos) << actual;
  }
}

TEST(xparser, let_refusals_name_the_constant_and_its_position) {
  // covers: rqlparser.parser-rql-string.11~1
  const std::string header(kLetHeader);
  const std::string reach                                      = std::to_string(rdb::limits::kMaxHistoryReach);
  const std::string over                                       = std::to_string(rdb::limits::kMaxHistoryReach + 1);
  const std::vector<std::pair<std::string, std::string>> cases = {
      {header + "\nSELECT s[?I] STREAM o FROM s",
       "line 2:9: constant ?I in field index is not declared; LET must precede its first use"},
      {header + "\nSELECT * STREAM o FROM s > ?X\nLET X = 1", "line 2:27: constant ?X in time shift is not declared"},
      {"LET I = 0\nLET I = 1\n" + header, "line 2:4: constant ?I is already declared on line 1"},
      {"LET X = foo\n" + header, "line 1:8 mismatched input 'foo'"},
      {"LET X = 1 + 2\n" + header, "line 1:10 extraneous input '+'"},
      {"LET X = 1\nLET Y = ?X\n" + header, "line 2:8 mismatched input '?X'"},
      {header + "\nSELECT s[? I] STREAM o FROM s", "line 2:9 token recognition error at: '? '"},
      {"LET A = 1\n" + header + "\nSELECT s[?A$B] STREAM o FROM s", "line 3:11 no viable alternative"},
      {"LET A$B = 1\n" + header, "line 1:4: constant name A$B must not contain '$'"},
      {"LET X = 2.5\n" + header + "\nSELECT * STREAM o FROM s@(?X, 2)",
       "line 3:26: constant ?X = 2.5 in AGSE step is not an integer"},
      {"LET X = 1/2\n" + header + "\nSELECT * STREAM o FROM s > ?X",
       "line 3:27: constant ?X = 1/2 in time shift is not an integer"},
      {"LET X = -1\n" + header + "\nSELECT s[?X] STREAM o FROM s",
       "line 3:9: constant ?X = -1 in field index must not be negative"},
      {"LET X = -3\n" + header + "\nSELECT s[?X-$] STREAM o[2] FROM s",
       "line 3:9: constant ?X = -3 in generator index must not be negative"},
      {"LET X = -1\n" + header + "\nSELECT s[0] STREAM o[2] FROM s\nSELECT * STREAM p FROM o[?X]",
       "line 4:25: constant ?X = -1 in stream index must not be negative"},
      {"LET X = 0\n" + header + "\nSELECT * STREAM o FROM s@(?X, 2)", "AGSE step ?X = 0 (line 3:26) must be greater than zero"},
      {"LET X = 0\n" + header + "\nSELECT * STREAM o FROM s@(1, -?X)",
       "AGSE window ?X = 0 (line 3:30) must be greater than zero"},
      {"LET X = " + over + "\n" + header + "\nSELECT * STREAM o FROM s > ?X",
       "time shift ?X = " + over + " (line 3:27) exceeds the limit " + reach},
      {"LET X = " + over + "\n" + header + "\nSELECT * STREAM o FROM s@(1, -?X)",
       "AGSE window ?X = " + over + " (line 3:30) exceeds the limit " + reach},
      {"LET X = 99999999999\n" + header, "line 1:4: value 99999999999 of constant ?X is out of range"},
      {"LET X = 1/0\n" + header, "line 1:4: fraction 1/0 of constant ?X has a zero denominator"},
      {"LET X = -3\n" + header + "\nSELECT * STREAM o FROM s RETENTION 4 ?X",
       "RETENTION segments ?X = -3 (line 3:37) must not be negative"},
      {"LET X = -2\nDECLARE a STRING[?X] STREAM s, 1 TEXTFILE 'in.txt'",
       "field size ?X = -2 (line 2:17) must be greater than zero"},
      {"LET B = 2\n" + header + "\nSELECT * STREAM o FROM s\nRULE r ON o WHEN o[0] = 1 DO DUMP ?B TO ?B",
       "dump range [2..2] is empty"},
      {"LET B = " + over + "\n" + header + "\nSELECT * STREAM o FROM s\nRULE r ON o WHEN o[0] = 1 DO DUMP -?B TO 1",
       "DUMP range bound ?B = " + over + " (line 4:35) exceeds the limit " + reach},
      {"DECLARE let INTEGER STREAM s, 1 TEXTFILE 'in.txt'", "mismatched input 'let'"},
  };
  for (const auto &[rql, expected] : cases) {
    SCOPED_TRACE(rql);
    const std::string status = letPlanStatus(rql);
    EXPECT_NE(status.find(expected), std::string::npos) << status;
    EXPECT_FALSE(isInternalCompilerError(status)) << status;
  }
  // Wartosci graniczne przechodza: ta sama granica co dla literalu, z obu stron znaku.
  EXPECT_EQ(letPlanStatus("LET X = " + reach + "\n" + header + "\nSELECT * STREAM o FROM s > ?X"), "OK");
  EXPECT_EQ(letPlanStatus("LET X = " + reach + "\n" + header + "\nSELECT * STREAM o FROM s@(1, -?X)"), "OK");
  EXPECT_EQ(letPlanStatus("LET X = -" + reach + "\n" + header + "\nSELECT * STREAM o FROM s@(1, ?X)"), "OK");
}

// --- LET i ?NAZWA (#440, etap B): rational_se i wyrazenia skalarne ------------------------------

TEST(xparser, let_constants_in_rational_and_scalar_contexts_compile_to_the_literal_plan) {
  // covers: rqlparser.parser-rql-string.12~1, rqlparser.parser-rql-string.13~1
  const std::string header(kLetHeader);
  const std::string device = "DECLARE a INTEGER STREAM d, 1 DEVICE 'dev.fifo' TIMEOUT ";
  // {plan z literalami, plan z LET}. Stala ma typ swojego literalu: calkowita, dziesietna i ulamek
  // w rational_se, INTEGER i FLOAT w wyrazeniu; odcisk porownuje takze typ kazdej wartosci programu.
  const std::vector<std::pair<std::string, std::string>> pairs = {
      {"DECLARE a INTEGER STREAM s, 2 TEXTFILE 's.txt'\nDECLARE a INTEGER STREAM t, 0.25 TEXTFILE 't.txt'\n"
       "DECLARE a INTEGER STREAM u, 1/40 TEXTFILE 'u.txt'",
       "LET I = 2\nLET D = 0.25\nLET F = 1/40\nDECLARE a INTEGER STREAM s, ?I TEXTFILE 's.txt'\n"
       "DECLARE a INTEGER STREAM t, ?D TEXTFILE 't.txt'\nDECLARE a INTEGER STREAM u, ?F TEXTFILE 'u.txt'"},
      {header + "\nSELECT * STREAM o FROM s & 2\nSELECT * STREAM p FROM s % 5/4\nSELECT * STREAM q FROM s - 3/2\n"
                "SELECT * STREAM r FROM s - 2.5",
       "LET DIV = 2\nLET MOD = 5/4\nLET RATE = 3/2\nLET SLOW = 2.5\n" + header +
           "\nSELECT * STREAM o FROM s & ?DIV\nSELECT * STREAM p FROM s % ?MOD\nSELECT * STREAM q FROM s - ?RATE\n"
           "SELECT * STREAM r FROM s - ?SLOW"},
      {device + "0.5", "LET T = 0.5\n" + device + "?T"},
      {device + "1/2", "LET T = -1/2\n" + device + "-?T"},
      {device + "0", "LET Z = 0\n" + device + "-?Z"},
      {device + "7", "LET T = 7\n" + device + "?T"},
      {header + "\nSELECT s[0]*3, s[1]*0.1 + -2, -2^2, s[0]^2, -9.81, 9.81, -0.5 STREAM o FROM s",
       "LET K = 3\nLET H = 0.1\nLET M = 2\nLET G = -9.81\nLET N = 0.5\n" + header +
           "\nSELECT s[0]*?K, s[1]*?H + -?M, -?M^2, s[0]^?M, ?G, -?G, -?N STREAM o FROM s"},
      {header + "\nSELECT * STREAM o FROM s\nRULE r ON o WHEN o[0] >= 250 AND o[1] < 0.5 DO DUMP -1 TO 1",
       "LET LIMIT = 250\nLET LOW = 0.5\n" + header +
           "\nSELECT * STREAM o FROM s\nRULE r ON o WHEN o[0] >= ?LIMIT AND o[1] < ?LOW DO DUMP -1 TO 1"},
      {header + "\nSELECT s[0]*2 STREAM o FROM s@(2, 4)\nSELECT o[0] STREAM p FROM o - 2",
       "LET N = 2\n" + header + "\nSELECT s[0]*?N STREAM o FROM s@(?N, 4)\nSELECT o[0] STREAM p FROM o - ?N"},
  };
  for (const auto &[literal, named] : pairs) {
    SCOPED_TRACE(named);
    const std::string expected = letPlanFingerprint(literal);
    ASSERT_EQ(expected.find("parse:"), std::string::npos) << expected;
    ASSERT_EQ(expected.find("compile:"), std::string::npos) << expected;
    const std::string actual = letPlanFingerprint(named);
    EXPECT_EQ(actual, expected);
    EXPECT_EQ(actual.find('?'), std::string::npos) << actual;
  }
}

TEST(xparser, let_refusals_in_rational_and_scalar_contexts) {
  // covers: rqlparser.parser-rql-string.12~1, rqlparser.parser-rql-string.13~1
  const std::string header(kLetHeader);
  const std::string declare                                    = "DECLARE a INTEGER STREAM s, ?X TEXTFILE 's.txt'";
  const std::string device                                     = "DECLARE a INTEGER STREAM d, 1 DEVICE 'dev.fifo' TIMEOUT ";
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"LET F = 1/40\n" + header + "\nSELECT s[0] * ?F STREAM o FROM s",
       "constant ?F = 1/40 (line 3:14) is a fraction, which an expression has no literal for"},
      {"LET X = -2\n" + declare, "interval ?X = -2 (line 2:28) must be greater than zero"},
      {"LET X = -0.5\n" + header + "\nSELECT * STREAM o FROM s - ?X",
       "interval ?X = -0.5 (line 3:27) must be greater than zero"},
      {"LET X = -1/2\n" + header + "\nSELECT * STREAM o FROM s & ?X",
       "interval ?X = -1/2 (line 3:27) must be greater than zero"},
      {"LET X = 0\n" + declare, "interval ?X = 0 (line 2:28) must be greater than zero"},
      {"LET X = 0/5\n" + header + "\nSELECT * STREAM o FROM s % ?X", "interval ?X = 0/5 (line 3:27) must be greater than zero"},
      {"LET X = 0.0\n" + declare, "interval ?X = 0.0 (line 2:28) must be greater than zero"},
      {"LET X = 0.00000001\n" + declare, "interval ?X = 0.00000001 (line 2:28) is out of range"},
      {"LET X = 3000000000.0\n" + declare, "interval ?X = 3000000000.0 (line 2:28) is out of range"},
      {"LET X = -2147483648\n" + declare, "interval ?X = -2147483648 (line 2:28) must be greater than zero"},
      {"LET T = -1\n" + device + "?T", "DECLARE d: TIMEOUT ?T = -1 (line 2:56) must not be negative"},
      {"LET T = 1\n" + device + "-?T", "DECLARE d: TIMEOUT ?T = 1 (line 2:57) must not be negative"},
      {"LET T = 86401\n" + device + "?T", "DECLARE d: TIMEOUT ?T = 86401 (line 2:56) exceeds the limit 86400 s"},
      {"LET T = -0.01\n" + device + "?T", "DECLARE d: TIMEOUT ?T = -0.01 (line 2:56) must not be negative"},
      {"LET X = -2147483648\n" + header + "\nSELECT -?X STREAM o FROM s",
       "expression -?X = -2147483648 (line 3:8) is out of range"},
      {"LET X = 1" + std::string(40, '0') + ".0\n" + header + "\nSELECT s[0] * ?X STREAM o FROM s",
       "expression ?X = 1" + std::string(40, '0') + ".0 (line 3:14) is out of range"},
      {header + "\nSELECT s[0] * ?Q STREAM o FROM s", "line 2:14: constant ?Q in expression is not declared"},
      {header + "\nSELECT * STREAM o FROM s\nRULE r ON o WHEN o[0] > ?Q DO DUMP 0 TO 1",
       "line 3:24: constant ?Q in expression is not declared"},
      {header + "\nSELECT * STREAM o FROM s - ?Q", "line 2:27: constant ?Q in interval is not declared"},
      {device + "?Q", "line 1:56: constant ?Q in TIMEOUT is not declared"},
      {"LET X = 2.5\n" + header + "\nSELECT s[?X] STREAM o FROM s", "constant ?X = 2.5 in field index is not an integer"},
      {"LET N = 1\n" + header + "\nSELECT * STREAM o FROM s - ?N/40", "line 3:29 extraneous input '/'"},
  };
  for (const auto &[rql, expected] : cases) {
    SCOPED_TRACE(rql);
    const std::string status = letPlanStatus(rql);
    EXPECT_NE(status.find(expected), std::string::npos) << status;
    EXPECT_FALSE(isInternalCompilerError(status)) << status;
  }
  // Wartosci graniczne TIMEOUT przechodza: 0 i 86400, takze przez negacje stalej ujemnej.
  EXPECT_EQ(letPlanStatus("LET T = 0\n" + device + "?T"), "OK");
  EXPECT_EQ(letPlanStatus("LET T = 86400\n" + device + "?T"), "OK");
  EXPECT_EQ(letPlanStatus("LET T = -86400\n" + device + "-?T"), "OK");
  EXPECT_EQ(letPlanStatus("LET X = 2147483647\n" + header + "\nSELECT -?X STREAM o FROM s"), "OK");
}

TEST(xparser, let_question_mark_inside_text_stays_text) {
  // covers: plansource.parse-plan-text.5~1
  // Napis, komentarz i polecenie SYSTEM wydziela lekser, wiec `?X` w nich nie jest odwolaniem:
  // stala zostaje nieuzyta, a tekst dochodzi do planu doslownie.
  qTree plan;
  const PlanSource loaded = parsePlanText(plan, "LET X = 1\n" + std::string(kLetHeader) +
                                                    "\nSELECT 'a?X' STREAM o FROM s /* ?Y */ // ?W\n"
                                                    "RULE r ON o WHEN o[0] = 1 DO SYSTEM 'echo ?Z'\n");
  ASSERT_EQ(loaded.status, "OK");
  EXPECT_EQ(loaded.warnings, std::vector<std::string>{"line 1: constant ?X is declared but never used"});
  EXPECT_EQ(plan.getQuery("o").lSchema.front().lProgram.front().getStr_(), "a?X");
  EXPECT_EQ(plan.getQuery("o").lRules.front().systemCommand, "echo ?Z");
}

TEST(xparser, let_constants_live_within_one_plan) {
  // covers: rqlparser.parser-rql-string.10~1, plansource.parse-plan-text.5~1, rqlparser.parser-rql-file-4-test.5~1
  const std::string header(kLetHeader);
  const std::string use = "SELECT s[?X] STREAM o FROM s";

  // Kolejne wiersze jednego planu widza stala; nastepny plan zaczyna od pustej tablicy.
  EXPECT_EQ(letPlanStatus("LET X = 1\n" + header + "\n" + use), "OK");
  EXPECT_NE(letPlanStatus(header + "\n" + use).find("constant ?X in field index is not declared"), std::string::npos);

  // Przeciazenie bez tablicy: stala nie wychodzi poza porcje - tak parsuje kanal ad-hoc.
  {
    qTree plan;
    ASSERT_EQ(std::get<0>(parserRQLString(plan, "LET X = 1")), "OK");
    ASSERT_EQ(std::get<0>(parserRQLString(plan, header)), "OK");
    EXPECT_NE(std::get<0>(parserRQLString(plan, use)).find("is not declared"), std::string::npos);
  }
  // Ta sama sekwencja z tablica wolajacego.
  {
    qTree plan;
    RqlConstants constants;
    std::vector<std::string> keywords;
    ASSERT_EQ(std::get<0>(parserRQLString(plan, "LET X = 1", keywords, 1, {}, constants)), "OK");
    EXPECT_EQ(keywords, std::vector<std::string>{"LET"});
    EXPECT_TRUE(plan.empty());
    ASSERT_EQ(std::get<0>(parserRQLString(plan, header, keywords, 2, {}, constants)), "OK");
    ASSERT_EQ(std::get<0>(parserRQLString(plan, use, keywords, 3, {}, constants)), "OK");
    EXPECT_TRUE(constants.at("X").used);
  }

  // Ostrzezenia nieuzytych stalych - w kolejnosci wierszy, nie nazw; plan odrzucony ich nie ma.
  {
    qTree plan;
    const PlanSource loaded = parsePlanText(plan, "LET B = 2\nLET A = 1\nLET X = 0\n" + header + "\n" + use);
    ASSERT_EQ(loaded.status, "OK");
    EXPECT_EQ(loaded.warnings, (std::vector<std::string>{"line 1: constant ?B is declared but never used",
                                                         "line 2: constant ?A is declared but never used"}));
    EXPECT_EQ(loaded.lines.size(), 5U);
  }
  {
    qTree plan;
    EXPECT_TRUE(parsePlanText(plan, "LET B = 2\n" + header + "\nSELECT s[?Q] STREAM o FROM s").warnings.empty());
  }

  // Plik testowy idzie ta sama droga co plan.
  {
    const std::string file = "ut_let_constants.rql";
    std::ofstream(file) << "LET X = 1\n" << header << '\n' << use << '\n';
    qTree plan;
    EXPECT_EQ(parserRQLFile_4Test(plan, file), "OK");
    std::filesystem::remove(file);
  }
}

// --- VAR i ?NAZWA (#531, etap A): odczyt zmiennej w wyrazeniach skalarnych ------------------------

TEST(xparser, var_reads_compile_to_variable_tokens_with_the_declared_type) {
  // covers: rqlparser.parser-rql-string.14~1, rqlparser.parser-rql-string.15~1, plansource.parse-plan-text.6~1
  // covers: exprsimplify.simplify-expression.13~1, expressionshape.infer-expression-shape.18~1
  qTree plan;
  const PlanSource loaded =
      parsePlanText(plan, "VAR K = 3\nVAR H = 0.1\nVAR R = 1/4\nVAR N = -2\nLET L = 0\n" + std::string(kLetHeader) +
                              "\nSELECT s[?L]*?K, ?H, ?R, -?N, ?K*0, ?K*2+3 STREAM o FROM s\n"
                              "RULE r ON o WHEN o[0] > ?K DO DUMP 0 TO 1");
  ASSERT_EQ(loaded.status, "OK");
  EXPECT_TRUE(loaded.warnings.empty());
  ASSERT_EQ(compiler(plan).compile(), "OK");

  // Deklaracje zostaja w planie, w kolejnosci tekstu i z typem literalu (D4).
  ASSERT_EQ(plan.variables.size(), 4U);
  EXPECT_EQ(plan.variables[0].name, "K");
  EXPECT_EQ(plan.variables[0].initial, rdb::descFldVT{3});
  EXPECT_EQ(plan.variables[1].initial, rdb::descFldVT{0.1F});
  EXPECT_EQ(plan.variables[2].initial, rdb::descFldVT{boost::rational<int>(1, 4)});
  EXPECT_EQ(plan.variables[3].initial, rdb::descFldVT{-2});

  const auto program = [](const std::list<token> &tokens) {
    std::ostringstream os;
    for (const auto &t : tokens)
      os << t << ";";
    return os.str();
  };
  const auto &fields = plan.getQuery("o").lSchema;
  ASSERT_EQ(fields.size(), 6U);
  std::vector<std::string> programs;
  std::vector<rdb::descFld> types;
  for (const auto &f : fields) {
    programs.push_back(program(f.lProgram));
    types.push_back(f.field_.rtype);
  }
  EXPECT_EQ(types,
            (std::vector<rdb::descFld>{rdb::INTEGER, rdb::FLOAT, rdb::RATIONAL, rdb::INTEGER, rdb::INTEGER, rdb::INTEGER}));
  EXPECT_NE(programs[0].find("PUSH_VAR(K[0]);MULTIPLY(0);"), std::string::npos) << programs[0];
  EXPECT_EQ(programs[1], "PUSH_VAR(H[1]);");
  EXPECT_EQ(programs[2], "PUSH_VAR(R[2]);");
  EXPECT_EQ(programs[3], "PUSH_VAR(N[3]);NEGATE(0);");
  // Zmienna nie jest stala: `?K*0` zostaje (NULL*0 to NULL), `?K*2+3` nie zwija sie do liczby.
  EXPECT_EQ(programs[4], "PUSH_VAR(K[0]);PUSH_VAL(0);MULTIPLY(0);");
  EXPECT_EQ(programs[5], "PUSH_VAR(K[0]);PUSH_VAL(2);MULTIPLY(0);PUSH_VAL(3);ADD(0);");
  EXPECT_NE(program(plan.getQuery("o").lRules.front().condition).find("PUSH_VAR(K[0]);CMP_GT(0);"), std::string::npos);

  // Nieuzyta zmienna dostaje to samo ostrzezenie co stala, w kolejnosci wierszy.
  qTree unused;
  EXPECT_EQ(parsePlanText(unused, "VAR U = 1\nLET C = 2\nVAR W = 2\n" + std::string(kLetHeader) + "\nSELECT ?W STREAM o FROM s")
                .warnings,
            (std::vector<std::string>{"line 1: variable ?U is declared but never used",
                                      "line 2: constant ?C is declared but never used"}));
}

TEST(xparser, var_refusals_name_the_variable_the_context_and_its_position) {
  // covers: rqlparser.parser-rql-string.14~1, rqlparser.parser-rql-string.16~1
  const std::string header(kLetHeader);
  const std::string var = "VAR V = 1\n";
  const auto misuse     = [](const std::string &where, const std::string &context) {
    return "line " + where + ": variable ?V cannot be used in " + context +
           "; VAR is allowed only in scalar expressions of SELECT and RULE WHEN";
  };
  const std::string rule = var + header + "\nSELECT * STREAM o FROM s\nRULE r ON o WHEN o[0] = 1 DO DUMP ";
  // D2: kazdy kontekst strukturalny, takze argument okna rekordowego (decyzja 2026-10-19).
  const std::vector<std::pair<std::string, std::string>> cases = {
      {var + header + "\nSELECT s[?V] STREAM o FROM s", misuse("3:9", "field index")},
      {var + header + "\nSELECT s[?V-$] STREAM o[2] FROM s", misuse("3:9", "generator index")},
      {var + header + "\nSELECT s[0] STREAM o[?V] FROM s", misuse("3:21", "stream generator size")},
      {var + header + "\nSELECT s[0] STREAM o[2] FROM s\nSELECT * STREAM p FROM o[?V]", misuse("4:25", "stream index")},
      {var + header + "\nSELECT * STREAM o FROM s@(?V, 2)", misuse("3:26", "AGSE step")},
      {var + header + "\nSELECT * STREAM o FROM s@(1, -?V)", misuse("3:30", "AGSE window")},
      {var + header + "\nSELECT * STREAM o FROM s > ?V", misuse("3:27", "time shift")},
      {var + header + "\nSELECT AVG(s[0] : ?V) STREAM o FROM s", misuse("3:18", "record window width")},
      {var + header + "\nSELECT AVG(s[0] * ?V : 3) STREAM o FROM s", misuse("3:18", "record window argument")},
      {var + header + "\nSELECT to_string(s[0] : ?V) STREAM o FROM s", misuse("3:24", "to_string width")},
      {var + header + "\nSELECT * STREAM o FROM s RETENTION ?V", misuse("3:35", "RETENTION capacity")},
      {var + header + "\nSELECT * STREAM o FROM s RETENTION 4 ?V", misuse("3:37", "RETENTION segments")},
      {var + header + "\nSELECT * STREAM o FROM s - ?V", misuse("3:27", "interval")},
      {var + header + "\nSELECT * STREAM o FROM s & ?V", misuse("3:27", "interval")},
      {var + header + "\nSELECT * STREAM o FROM s % ?V", misuse("3:27", "interval")},
      {rule + "-?V TO 1", misuse("4:35", "DUMP range bound")},
      {rule + "0 TO 1 RETENTION ?V", misuse("4:51", "DUMP RETENTION")},
      {var + "DECLARE a INTEGER STREAM d, ?V TEXTFILE 'd.txt'", misuse("2:28", "interval")},
      {var + "DECLARE a INTEGER STREAM d, 1 DEVICE 'dev.fifo' TIMEOUT ?V", misuse("2:56", "TIMEOUT")},
      {var + "DECLARE a STRING[?V] STREAM s, 1 TEXTFILE 'in.txt'", misuse("2:17", "field size")},
      // D5: jedna przestrzen nazw dla LET i VAR.
      {"VAR X = 1\nVAR X = 2\n" + header, "line 2:4: variable ?X is already declared on line 1"},
      {"LET X = 1\nVAR X = 2\n" + header, "line 2:4: variable ?X is already declared as constant on line 1"},
      {"VAR X = 1\nLET X = 2\n" + header, "line 2:4: constant ?X is already declared as variable on line 1"},
      {"VAR A$B = 1\n" + header, "line 1:4: variable name A$B must not contain '$'"},
      {header + "\nSELECT ?X STREAM o FROM s\nVAR X = 1", "line 2:7: constant ?X in expression is not declared"},
      // Prawa strona to jeden literal liczbowy; napis jest poza zakresem (D4).
      {"VAR X = 'txt'\n" + header, "line 1:8 mismatched input ''txt''"},
      {"VAR X = s[0]\n" + header, "line 1:8 mismatched input 's'"},
      {"VAR X = 99999999999\n" + header, "line 1:4: value 99999999999 of variable ?X is out of range"},
      {"VAR X = 1" + std::string(40, '0') + ".0\n" + header,
       "line 1:4: value 1" + std::string(40, '0') + ".0 of variable ?X is out of range"},
      {"VAR X = 1/0\n" + header, "line 1:4: fraction 1/0 of variable ?X has a zero denominator"},
      {"DECLARE var INTEGER STREAM s, 1 TEXTFILE 'in.txt'", "mismatched input 'var'"},
  };
  for (const auto &[rql, expected] : cases) {
    SCOPED_TRACE(rql);
    const std::string status = letPlanStatus(rql);
    EXPECT_NE(status.find(expected), std::string::npos) << status;
    EXPECT_FALSE(isInternalCompilerError(status)) << status;
  }
  // Ten sam odczyt w wyrazeniu skalarnym SELECT i RULE WHEN przechodzi; zmienna obok okna tez.
  EXPECT_EQ(
      letPlanStatus(var + header + "\nSELECT AVG(s[0] : 3) * ?V STREAM o FROM s\nRULE r ON o WHEN o[0] > ?V DO DUMP 0 TO 1"),
      "OK");
}

TEST(xparser, var_lives_within_one_plan) {
  // covers: rqlparser.parser-rql-string.14~1
  const std::string use = "SELECT ?X STREAM o FROM s";
  // Przeciazenie bez tablicy parsuje z pusta tablica: zmienna planu nie jest w nim widoczna, mimo ze
  // jej deklaracja stoi w qTree::variables. Kanal ad-hoc podaje tablice planVariableNames() - nizej.
  qTree plan;
  ASSERT_EQ(std::get<0>(parserRQLString(plan, "VAR X = 1")), "OK");
  EXPECT_EQ(plan.variables.size(), 1U);
  EXPECT_TRUE(plan.empty());
  ASSERT_EQ(std::get<0>(parserRQLString(plan, kLetHeader)), "OK");
  EXPECT_NE(std::get<0>(parserRQLString(plan, use)).find("constant ?X in expression is not declared"), std::string::npos);
  // Nastepny plan zaczyna bez zmiennych.
  qTree next;
  EXPECT_NE(parsePlanText(next, std::string(kLetHeader) + "\n" + use).status.find("is not declared"), std::string::npos);
  EXPECT_TRUE(next.variables.empty());
}

TEST(xparser, adhoc_sees_plan_variables_but_not_plan_constants) {
  // covers: rqlparser.plan-variable-names.1~1, rqlparser.plan-variable-names.2~1
  qTree plan;
  ASSERT_EQ(parsePlanText(plan, "LET C = 2\nVAR K = 3\nVAR H = 0.5\n" + std::string(kLetHeader) +
                                    "\nSELECT s[0] * ?C, ?K, ?H STREAM o FROM s\nRULE r ON o WHEN o[0] > ?K DO SET ?K = o[0]")
                .status,
            "OK");
  ASSERT_EQ(compiler(plan).compile(), "OK");

  const RqlConstants names = planVariableNames(plan);
  ASSERT_EQ(names.size(), 2U);
  EXPECT_FALSE(names.contains("C"));
  EXPECT_EQ(names.at("K").variable.value_or(99), 0U);
  EXPECT_EQ(names.at("H").variable.value_or(99), 1U);
  EXPECT_EQ(names.at("K").line, 2U);

  // Jak executorsm::getAdHoc: kopia zywego planu, tablica z kopii, kompilacja kopii.
  const auto adhoc = [&plan](const std::string &rql, qTree &copy) {
    copy                        = plan;
    RqlConstants planNames      = planVariableNames(copy);
    std::vector<std::string> kw = {};
    const std::string status    = std::get<0>(parserRQLString(copy, rql, kw, 1, {}, planNames));
    return status == "OK" ? compiler(copy).compile() : status;
  };
  const auto program = [](const std::list<token> &tokens) {
    std::ostringstream os;
    for (const auto &t : tokens)
      os << t << ";";
    return os.str();
  };

  // Odczyt zmiennej planu: ten sam indeks co w planie, typ z deklaracji.
  qTree read;
  ASSERT_EQ(adhoc("SELECT o[0], ?H STREAM p FROM o", read), "OK");
  const auto &fields = read.getQuery("p").lSchema;
  ASSERT_EQ(fields.size(), 2U);
  EXPECT_EQ(program(fields.back().lProgram), "PUSH_VAR(H[1]);");
  EXPECT_EQ(fields.back().field_.rtype, rdb::FLOAT);

  // Regula SET: cel w tablicy planu, numer w tekscie za kazda regula planu (D3).
  qTree set;
  ASSERT_EQ(adhoc("RULE count ON o WHEN 1 = 1 DO SET ?K = ?K + 1", set), "OK");
  const auto &rules = set.getQuery("o").lRules;
  ASSERT_EQ(rules.size(), 2U);
  EXPECT_EQ(rules.back().action, rule::SET);
  EXPECT_EQ(rules.back().setTarget, 0U);
  EXPECT_GT(rules.back().textOrder, rules.front().textOrder);

  // Stala LET planu nie jest widoczna (#440 O1); kolizja nazwy wskazuje wiersz deklaracji w planie.
  qTree refused;
  EXPECT_NE(adhoc("SELECT ?C STREAM p FROM o", refused).find("line 1:7: constant ?C in expression is not declared"),
            std::string::npos);
  EXPECT_NE(adhoc("RULE x ON o WHEN 1 = 1 DO SET ?C = 1", refused).find("variable ?C in DO SET is not declared"),
            std::string::npos);
  EXPECT_NE(adhoc("VAR K = 1", refused).find("line 1:4: variable ?K is already declared on line 2"), std::string::npos);
  // D4 w kopii: niezgodny typ prawej strony to odmowa kompilacji.
  EXPECT_NE(adhoc("RULE x ON o WHEN 1 = 1 DO SET ?K = ?H", refused).find("expression is FLOAT, but variable ?K is INTEGER"),
            std::string::npos);
}

// --- DO SET ?NAZWA = wyrazenie (#531, etap B) ------------------------------------------------------

namespace {

/// Status parsowania, a po nim kompilacji - odmowy D4 wydaje dopiero kompilator.
std::string setPlanStatus(const std::string &rql) {
  qTree plan;
  const PlanSource loaded = parsePlanText(plan, rql);
  if (loaded.status != "OK") return loaded.status;
  return compiler(plan).compile();
}

}  // namespace

TEST(xparser, set_rules_carry_target_value_program_and_text_order) {
  // covers: rqlparser.parser-rql-string.17~1, compiler.compiler.15~1
  qTree plan;
  // Wolny strumien `slow` stoi w tekscie miedzy regulami, ale w planie po strumieniu `o` - numer
  // reguly bierze sie z tekstu, nie z kolejnosci wykonania (D3).
  const PlanSource loaded =
      parsePlanText(plan, "VAR K = 3\nVAR H = 0.5\nLET C = 2\n" + std::string(kLetHeader) +
                              "\nDECLARE z INTEGER STREAM w, 2 TEXTFILE 'w.txt'\nSELECT s[0], s[1] STREAM o FROM s\n"
                              "SELECT w[0] STREAM slow FROM w\n"
                              "RULE first ON o WHEN o[0] > ?K DO SET ?K = ?K * 0 + o[1] * ?C\n"
                              "RULE second ON slow WHEN 1 = 1 do set ?H = to_float(slow[0]) * ?H\n"
                              "RULE third ON o WHEN o[0] < 0 DO DUMP 0 TO 1");
  ASSERT_EQ(loaded.status, "OK");
  // Zmienna, ktora tylko pisze SET, jest uzyta - bez ostrzezenia.
  EXPECT_TRUE(loaded.warnings.empty());
  ASSERT_EQ(compiler(plan).compile(), "OK");

  const auto program = [](const std::list<token> &tokens) {
    std::ostringstream os;
    for (const auto &t : tokens)
      os << t << ";";
    return os.str();
  };
  const auto &onO    = plan.getQuery("o").lRules;
  const auto &onSlow = plan.getQuery("slow").lRules;
  ASSERT_EQ(onO.size(), 2U);
  ASSERT_EQ(onSlow.size(), 1U);
  const rule &first  = onO.front();
  const rule &second = onSlow.front();
  EXPECT_EQ(first.action, rule::SET);
  EXPECT_EQ(first.setTarget, 0U);
  EXPECT_EQ(first.setPosition, "line 8:38");
  // `?K * 0` nie znika: zmienna nie jest stala (NULL * 0 to NULL); stala LET jest juz liczba.
  EXPECT_EQ(program(first.setValue), "PUSH_VAR(K[0]);PUSH_VAL(0);MULTIPLY(0);PUSH_ID(o[1]);PUSH_VAL(2);MULTIPLY(0);ADD(0);");
  EXPECT_EQ(second.action, rule::SET);
  EXPECT_EQ(second.setTarget, 1U);
  EXPECT_EQ(onO.back().action, rule::DUMP);
  EXPECT_EQ(first.textOrder, 0U);
  EXPECT_EQ(second.textOrder, 1U);
  EXPECT_EQ(onO.back().textOrder, 2U);
}

TEST(xparser, set_refusals_name_the_target_the_rule_and_the_position) {
  // covers: rqlparser.parser-rql-string.17~1, compiler.compiler.15~1
  const std::string head = "VAR V = 1\nVAR H = 0.5\nVAR R = 1/2\nLET C = 2\n" + std::string(kLetHeader) +
                           "\nSELECT s[0], s[1] STREAM o FROM s\nRULE r ON o WHEN o[0] > 0 DO ";
  const auto mismatch = [](const std::string &where, const std::string &name, const std::string &got,
                           const std::string &declared) {
    return "line 7:" + where + ": rule 'r' on stream 'o': DO SET ?" + name + " - expression is " + got + ", but variable ?" +
           name + " is " + declared + " (declared by VAR)";
  };
  const std::vector<std::pair<std::string, std::string>> cases = {
      // Cel: tylko zmienna VAR.
      {head + "SET ?C = 1", "line 7:33: constant ?C cannot be the target of DO SET; declare it with VAR"},
      {head + "SET ?Z = 1", "line 7:33: variable ?Z in DO SET is not declared; VAR must precede its first use"},
      {head + "SET V = 1", "line 7:33 mismatched input 'V'"},
      // D9: jedna akcja na regule.
      {head + "SET ?V = 1 DUMP 0 TO 1", "line 7:40 extraneous input 'DUMP'"},
      // D4: typ z deklaracji, bez niejawnej konwersji.
      {head + "SET ?V = o[0] * 0.5", mismatch("33", "V", "FLOAT", "INTEGER")},
      {head + "SET ?H = o[0]", mismatch("33", "H", "INTEGER", "FLOAT")},
      {head + "SET ?H = to_double(o[0])", mismatch("33", "H", "DOUBLE", "FLOAT")},
      {head + "SET ?R = o[0]", mismatch("33", "R", "INTEGER", "RATIONAL")},
      {head + "SET ?V = s[2]", "Stream 'o': rule 'r' refers to stream 's'"},
      {head + "SET ?V = AVG(o[0] : 3)", "Stream 'o' uses a window aggregate in DO SET of rule 'r', which is not supported"},
      {head + "SET ?V = Unknown(o[0])", "Unknown"},
  };
  for (const auto &[rql, expected] : cases) {
    SCOPED_TRACE(rql);
    const std::string status = setPlanStatus(rql);
    EXPECT_NE(status.find(expected), std::string::npos) << status;
    EXPECT_FALSE(isInternalCompilerError(status)) << status;
  }
  // Jawna konwersja do typu zmiennej przechodzi; tak samo RATIONAL z wyrazenia RATIONAL.
  EXPECT_EQ(setPlanStatus(head + "SET ?H = to_float(o[0]) * ?H"), "OK");
  EXPECT_EQ(setPlanStatus(head + "SET ?V = to_integer(?H * 2)"), "OK");
  EXPECT_EQ(setPlanStatus(head + "SET ?R = ?R * ?R"), "OK");
  // Regula SET na rodzinie generatora: N kopii z tym samym numerem w tekscie pisaloby jedna zmienna.
  EXPECT_NE(setPlanStatus("VAR V = 1\n" + std::string(kLetHeader) +
                          "\nSELECT s[$] STREAM cell[2] FROM s\nRULE r ON cell WHEN 1 = 1 DO SET ?V = 5")
                .find("Rule 'r' on stream generator 'cell' uses DO SET: its 2 instances would write one variable"),
            std::string::npos);
  // Regula na deklaracji to odmowa jak dla DUMP.
  EXPECT_NE(setPlanStatus("VAR V = 1\n" + std::string(kLetHeader) + "\nRULE r ON s WHEN 1 = 1 DO SET ?V = 2")
                .find("cannot be attached to declaration stream 's'"),
            std::string::npos);
}

// --- Jawny typ zmiennej `VAR NAZWA : TYP = literal` (#546, etap H) --------------------------------

TEST(xparser, var_type_annotation_converts_the_declared_literal) {
  // covers: rqlparser.parser-rql-string.18~1, rqlparser.parser-rql-string.20~1, rqlparser.parser-rql-string.21~1
  // Macierz H3: literal x typ. nullopt to odmowa z nazwa, typem i pozycja. Ta sama macierz obowiazuje
  // stala LET z adnotacja (#547, L3).
  using V      = std::optional<rdb::descFldVT>;
  const auto R = [](const int nom, const int den) { return V{boost::rational<int>(nom, den)}; };
  struct Case {
    std::string literal;
    V integer, uint, floating, doubling, rational;
  };
  const std::vector<Case> matrix = {
      {"10", V{10}, V{10U}, V{10.0F}, V{10.0}, R(10, 1)},
      {"-1", V{-1}, std::nullopt, V{-1.0F}, V{-1.0}, R(-1, 1)},
      {"2.5", std::nullopt, std::nullopt, V{2.5F}, V{2.5}, R(5, 2)},
      {"4/2", V{2}, V{2U}, V{2.0F}, V{2.0}, R(2, 1)},
      {"1/3", std::nullopt, std::nullopt, V{static_cast<float>(1.0 / 3)}, V{1.0 / 3}, R(1, 3)},
      {"0.123456789012", std::nullopt, std::nullopt, V{0.123456789012F}, V{0.123456789012}, std::nullopt},
      // Poza macierza z issue: zero czesci ulamkowej jest dokladne, zakres UINT siega dalej niz int,
      // mianownik 2^20 zapisany 20 cyframi jest dokladny, zera wiodace nie znacza liczby osemkowej.
      {"2.0", V{2}, V{2U}, V{2.0F}, V{2.0}, R(2, 1)},
      {"3000000000", std::nullopt, V{3000000000U}, V{3000000000.0F}, V{3000000000.0}, std::nullopt},
      {"4294967296", std::nullopt, std::nullopt, V{4294967296.0F}, V{4294967296.0}, std::nullopt},
      {"-2147483648", V{std::numeric_limits<int>::min()}, std::nullopt, V{-2147483648.0F}, V{-2147483648.0},
       R(std::numeric_limits<int>::min(), 1)},
      {"0.00000095367431640625", std::nullopt, std::nullopt, V{0.00000095367431640625F}, V{0.00000095367431640625},
       R(1, 1048576)},
      {"007", V{7}, V{7U}, V{7.0F}, V{7.0}, R(7, 1)},
      {"-0.5", std::nullopt, std::nullopt, V{-0.5F}, V{-0.5}, R(-1, 2)},
  };
  for (const auto &row : matrix) {
    for (const auto &[type, expected] : std::vector<std::pair<std::string, V>>{{"INTEGER", row.integer},
                                                                               {"UINT", row.uint},
                                                                               {"FLOAT", row.floating},
                                                                               {"DOUBLE", row.doubling},
                                                                               {"RATIONAL", row.rational}}) {
      const std::string rql =
          "VAR X : " + type + " = " + row.literal + "\n" + std::string(kLetHeader) + "\nSELECT s[0], ?X STREAM o FROM s";
      SCOPED_TRACE(rql);
      {
        // LET: odwolanie w wyrazeniu to jeden PUSH_VAL w typie z adnotacji, a pole SELECT ma ten typ (L4).
        qTree let;
        const PlanSource loaded = parsePlanText(let, "LET" + rql.substr(3));
        if (!expected)
          EXPECT_EQ(loaded.status, "line 1:4: value " + row.literal + " of constant ?X is out of range for " + type);
        else {
          ASSERT_EQ(loaded.status, "OK");
          ASSERT_EQ(compiler(let).compile(), "OK");
          const auto &field = let.getQuery("o").lSchema.back();
          ASSERT_EQ(field.lProgram.size(), 1U);
          EXPECT_EQ(field.lProgram.front().getCommandID(), PUSH_VAL);
          EXPECT_EQ(field.lProgram.front().getVT(), *expected);
          EXPECT_EQ(field.field_.rtype, static_cast<rdb::descFld>(expected->index()));
        }
      }
      qTree plan;
      const PlanSource loaded = parsePlanText(plan, rql);
      if (!expected) {
        EXPECT_EQ(loaded.status, "line 1:4: value " + row.literal + " of variable ?X is out of range for " + type);
        continue;
      }
      ASSERT_EQ(loaded.status, "OK");
      ASSERT_EQ(plan.variables.size(), 1U);
      EXPECT_EQ(plan.variables[0].initial, *expected);
      ASSERT_EQ(compiler(plan).compile(), "OK");
      // Typ pola SELECT czytajacego zmienna to typ z adnotacji.
      EXPECT_EQ(plan.getQuery("o").lSchema.back().field_.rtype, static_cast<rdb::descFld>(expected->index()));
    }
  }

  // Pisownia typow jak w DECLARE; typ spoza H2 i wielkosc liter spoza listy to blad skladni.
  EXPECT_EQ(letPlanStatus("VAR X : Uint = 1\nVAR Y : Rational = 1\nVAR Z : Double = 1\n" + std::string(kLetHeader) +
                          "\nSELECT s[0], ?X, ?Y, ?Z STREAM o FROM s"),
            "OK");
  EXPECT_EQ(letPlanStatus("LET X : Uint = 1\nLET Y : Rational = 1\nLET Z : Double = 1\n" + std::string(kLetHeader) +
                          "\nSELECT s[0], ?X, ?Y, ?Z STREAM o FROM s"),
            "OK");
  for (const std::string type : {"BYTE", "STRING", "rational", "INTPAIR"}) {
    for (const std::string keyword : {"VAR", "LET"}) {
      SCOPED_TRACE(keyword + " " + type);
      const std::string status = letPlanStatus(keyword + " X : " + type + " = 1\n" + std::string(kLetHeader));
      EXPECT_TRUE(status.starts_with("line 1:8 ")) << status;
      EXPECT_FALSE(isInternalCompilerError(status)) << status;
    }
  }
  // Wartosc spoza double nie przechodzi juz przez deklaracje, jak bez adnotacji.
  EXPECT_EQ(letPlanStatus("VAR X : DOUBLE = " + std::string(400, '9') + ".0\n" + std::string(kLetHeader)),
            "line 1:4: value " + std::string(400, '9') + ".0 of variable ?X is out of range");
  // RATIONAL jest od #546 slowem zastrzezonym, tak jak pozostale nazwy typow.
  EXPECT_NE(letPlanStatus("DECLARE RATIONAL INTEGER STREAM s, 1 TEXTFILE 'in.txt'"), "OK");
}

TEST(xparser, set_single_literal_converts_to_the_variable_type) {
  // covers: rqlparser.parser-rql-string.19~1, compiler.compiler.16~1
  const std::string head =
      "VAR N : UINT = 5\nVAR R : RATIONAL = 0\nVAR F = 0.5\nVAR D : DOUBLE = 0\nVAR V = 1\n"
      "LET Q = 1/4\nLET I = 3\n" +
      std::string(kLetHeader) + "\nSELECT s[0], s[1] STREAM o FROM s\nRULE r ON o WHEN o[0] > 0 DO ";
  // Prawa strona SET po parsowaniu albo status odmowy.
  const auto setValue = [&head](const std::string &action) -> std::variant<std::string, std::list<token>> {
    qTree plan;
    const PlanSource loaded = parsePlanText(plan, head + action);
    if (loaded.status != "OK") return loaded.status;
    const std::string compiled = compiler(plan).compile();
    if (compiled != "OK") return compiled;
    return plan.getQuery("o").lRules.front().setValue;
  };
  const auto single = [&setValue](const std::string &action) -> std::optional<rdb::descFldVT> {
    const auto result = setValue(action);
    if (const auto *status = std::get_if<std::string>(&result)) {
      ADD_FAILURE() << action << ": " << *status;
      return std::nullopt;
    }
    const auto &program = std::get<std::list<token>>(result);
    if (program.size() != 1 || program.front().getCommandID() != PUSH_VAL) {
      ADD_FAILURE() << action << ": not a single PUSH_VAL";
      return std::nullopt;
    }
    return program.front().getVT();
  };
  const auto refusal = [&setValue](const std::string &action) {
    const auto result  = setValue(action);
    const auto *status = std::get_if<std::string>(&result);
    return status != nullptr ? *status : std::string("OK");
  };

  // Literal i stala LET w typie zmiennej, z tekstu: 0.1 to dokladnie 1/10, a DOUBLE nie przechodzi przez float.
  EXPECT_EQ(single("SET ?N = 0"), rdb::descFldVT{0U});
  EXPECT_EQ(single("SET ?N = 3000000000"), rdb::descFldVT{3000000000U});
  EXPECT_EQ(single("SET ?N = ?I"), rdb::descFldVT{3U});
  EXPECT_EQ(single("SET ?R = 0.1"), rdb::descFldVT{boost::rational<int>(1, 10)});
  EXPECT_EQ(single("SET ?R = ?Q"), rdb::descFldVT{boost::rational<int>(1, 4)});
  EXPECT_EQ(single("SET ?R = -?Q"), rdb::descFldVT{boost::rational<int>(-1, 4)});
  EXPECT_EQ(single("SET ?R = -3"), rdb::descFldVT{boost::rational<int>(-3, 1)});
  EXPECT_EQ(single("SET ?F = 0"), rdb::descFldVT{0.0F});
  EXPECT_EQ(single("SET ?D = 0.1"), rdb::descFldVT{0.1});
  EXPECT_EQ(single("SET ?V = 2.0"), rdb::descFldVT{2});
  // Literal juz w typie zmiennej daje ten sam token co przed #546.
  EXPECT_EQ(single("SET ?V = -7"), rdb::descFldVT{-7});
  EXPECT_EQ(single("SET ?F = 0.25"), rdb::descFldVT{0.25F});

  // Literal bez wartosci w typie zmiennej: odmowa z celem, typem i pozycja celu.
  EXPECT_EQ(refusal("SET ?N = -1"), "line 10:33: value -1 in DO SET ?N is out of range for UINT");
  EXPECT_EQ(refusal("SET ?V = 2.5"), "line 10:33: value 2.5 in DO SET ?V is out of range for INTEGER");
  EXPECT_EQ(refusal("SET ?V = ?Q"), "line 10:33: value ?Q = 1/4 in DO SET ?V is out of range for INTEGER");
  EXPECT_EQ(refusal("SET ?R = 0.123456789012"), "line 10:33: value 0.123456789012 in DO SET ?R is out of range for RATIONAL");

  // Kazde inne wyrazenie zostaje pod D4: `1/4` to dzielenie calkowite, nawias to wyrazenie, a odmowy
  // liscia, ktory okazal sie poczatkiem wiekszego wyrazenia, wracaja.
  const auto mismatch = [](const std::string &name, const std::string &got, const std::string &declared) {
    return "line 10:33: rule 'r' on stream 'o': DO SET ?" + name + " - expression is " + got + ", but variable ?" + name +
           " is " + declared +
           " (declared by VAR); no implicit conversion, use an explicit conversion function or declare VAR " + name + " : " +
           got + " = ...";
  };
  EXPECT_EQ(refusal("SET ?N = 1/4"), mismatch("N", "INTEGER", "UINT"));
  EXPECT_EQ(refusal("SET ?R = 1/4"), mismatch("R", "INTEGER", "RATIONAL"));
  EXPECT_EQ(refusal("SET ?N = (0)"), mismatch("N", "INTEGER", "UINT"));
  EXPECT_EQ(refusal("SET ?R = ?Q * 2"),
            "constant ?Q = 1/4 (line 10:38) is a fraction, which an expression has no literal for; write it as a decimal");
  EXPECT_EQ(refusal("SET ?N = 3000000000 + ?N"), "numeric literal 3000000000 is out of range");
  EXPECT_EQ(refusal("SET ?N = ?Z"), "line 10:38: constant ?Z in expression is not declared; LET must precede its first use");
  EXPECT_EQ(refusal("SET ?F = o[0] * 0.5 + ?D"), mismatch("F", "DOUBLE", "FLOAT"));

  // H4: bez podpowiedzi, gdy typu wyrazenia zmienna miec nie moze.
  const std::string text = refusal("SET ?V = to_string(o[0])");
  EXPECT_TRUE(
      text.ends_with("but variable ?V is INTEGER (declared by VAR); no implicit conversion, use an explicit "
                     "conversion function"))
      << text;
}

// --- LET z jawnym typem (#547): wyrazenie, SET i konteksty strukturalne -------------------------

TEST(xparser, let_type_annotation_in_expressions_set_and_structural_contexts) {
  // covers: rqlparser.parser-rql-string.21~1, rqlparser.parser-rql-string.22~1, rqlparser.parser-rql-string.19~1
  const std::string consts =
      "LET K : DOUBLE = 0.1\nLET Q : RATIONAL = 1/4\nLET N : UINT = 3000000000\nLET F : FLOAT = 0.1\n"
      "LET I : INTEGER = 4/2\nLET Z : UINT = 0\nLET M : INTEGER = -2147483648\n";
  const std::string header = "DECLARE a INTEGER, b UINT, c DOUBLE STREAM s, 1 TEXTFILE 'in.txt'";
  const std::string plan   = consts + header + "\nSELECT ";  // instrukcja SELECT w wierszu 9
  // L4: program i typ pola SELECT; stala daje PUSH_VAL w typie z adnotacji, minus neguje w tym typie.
  const auto field = [&plan](const std::string &expression) -> std::pair<std::list<token>, rdb::descFld> {
    qTree tree;
    const PlanSource loaded = parsePlanText(tree, plan + expression + " STREAM o FROM s");
    EXPECT_EQ(loaded.status, "OK") << expression;
    EXPECT_EQ(compiler(tree).compile(), "OK") << expression;
    if (!tree.exists("o")) return {};
    const auto &f = tree.getQuery("o").lSchema.back();
    return {f.lProgram, f.field_.rtype};
  };
  const auto values = [](const std::list<token> &program) {
    std::vector<rdb::descFldVT> found;
    for (const auto &tk : program)
      if (tk.getCommandID() == PUSH_VAL) found.push_back(tk.getVT());
    return found;
  };
  using VT = rdb::descFldVT;
  const VT quarter{boost::rational<int>(1, 4)};
  {
    const auto [program, type] = field("s[2] * ?K");
    EXPECT_EQ(values(program), std::vector<VT>{VT{0.1}});
    EXPECT_EQ(type, rdb::DOUBLE);
  }
  {
    const auto [program, type] = field("s[0] * ?Q");
    EXPECT_EQ(values(program), std::vector<VT>{quarter});
    EXPECT_EQ(type, rdb::RATIONAL);
  }
  {
    const auto [program, type] = field("s[1] + ?N");
    EXPECT_EQ(values(program), std::vector<VT>{VT{3000000000U}});
    EXPECT_EQ(type, rdb::UINT);
  }
  EXPECT_EQ(values(field("-?Q").first), std::vector<VT>{VT{boost::rational<int>(-1, 4)}});
  EXPECT_EQ(values(field("-?K").first), std::vector<VT>{VT{-0.1}});
  EXPECT_EQ(values(field("?F").first), std::vector<VT>{VT{0.1F}});
  EXPECT_EQ(values(field("?I").first), std::vector<VT>{VT{2}});
  EXPECT_EQ(values(field("-?Z").first), std::vector<VT>{VT{0U}});
  EXPECT_EQ(field("?Q").second, rdb::RATIONAL);
  {
    qTree tree;
    ASSERT_EQ(parsePlanText(tree, plan + "s[0] STREAM o FROM s\nRULE r ON o WHEN s[1] > ?N DO DUMP 0 TO 1").status, "OK");
    EXPECT_EQ(values(tree.getQuery("o").lRules.front().condition), std::vector<VT>{VT{3000000000U}});
  }
  // Negacja bez wartosci w typie z adnotacji: odmowa z nazwa, typem i pozycja.
  EXPECT_EQ(letPlanStatus(plan + "-?N STREAM o FROM s"), "expression -?N = 3000000000 (line 9:8) is out of range for UINT");
  EXPECT_EQ(letPlanStatus(plan + "s[0] + -?M STREAM o FROM s"),
            "expression -?M = -2147483648 (line 9:15) is out of range for INTEGER");

  // SET (O3 bez zmian): cala prawa strona bedaca stala konwertuje sie z TEKSTU stalej do typu zmiennej,
  // niezaleznie od adnotacji - 0.1 DOUBLE do RATIONAL to dokladnie 1/10. Kazde inne wyrazenie - D4.
  const std::string rule = "VAR V = 1\nVAR R : RATIONAL = 0\nVAR D : DOUBLE = 0\n" + consts + header +
                           "\nSELECT s[0] STREAM o FROM s\nRULE r ON o WHEN o[0] > 0 DO ";  // RULE w wierszu 13
  const auto setValue = [&rule](const std::string &action) -> std::variant<std::string, std::list<token>> {
    qTree tree;
    const PlanSource loaded = parsePlanText(tree, rule + action);
    if (loaded.status != "OK") return loaded.status;
    if (const std::string compiled = compiler(tree).compile(); compiled != "OK") return compiled;
    return tree.getQuery("o").lRules.front().setValue;
  };
  const auto setSingle = [&setValue, &values](const std::string &action) {
    const auto result = setValue(action);
    if (const auto *status = std::get_if<std::string>(&result)) return std::vector<VT>{VT{*status}};
    return values(std::get<std::list<token>>(result));
  };
  EXPECT_EQ(setSingle("SET ?R = ?K"), std::vector<VT>{VT{boost::rational<int>(1, 10)}});
  EXPECT_EQ(setSingle("SET ?V = ?I"), std::vector<VT>{VT{2}});
  EXPECT_EQ(setSingle("SET ?V = ?Q"),
            std::vector<VT>{VT{"line 13:33: value ?Q = 1/4 in DO SET ?V is out of range for INTEGER"}});
  // Odmowa liscia `-?N` (negacja UINT) czeka na exitSetpart i przepada, bo -3000000000 jest DOUBLE.
  EXPECT_EQ(setSingle("SET ?D = -?N"), std::vector<VT>{VT{-3000000000.0}});
  EXPECT_EQ(setSingle("SET ?R = -?N"),
            std::vector<VT>{VT{"line 13:33: value -?N = -3000000000 in DO SET ?R is out of range for RATIONAL"}});
  EXPECT_EQ(setSingle("SET ?V = -?Z"), std::vector<VT>{VT{0}});
  EXPECT_EQ(setSingle("SET ?V = ?Q * 2"),
            std::vector<VT>{VT{"line 13:33: rule 'r' on stream 'o': DO SET ?V - expression is RATIONAL, but variable ?V is "
                               "INTEGER (declared by VAR); no implicit conversion, use an explicit conversion function or "
                               "declare VAR V : RATIONAL = ..."}});

  // L5: w kontekscie strukturalnym tylko adnotacja naturalna dla niego, z wartoscia po konwersji L3 -
  // plan nie do odroznienia od literalowego.
  const std::string let                                        = std::string(kLetHeader);
  const std::string device                                     = "DECLARE a INTEGER STREAM d, 1 DEVICE 'dev.fifo' TIMEOUT ";
  const std::vector<std::pair<std::string, std::string>> pairs = {
      {let + "\nSELECT * STREAM o FROM s > 2", "LET W : INTEGER = 4/2\n" + let + "\nSELECT * STREAM o FROM s > ?W"},
      {let + "\nSELECT s[1-$] STREAM o[2] FROM s\nSELECT o$1[0] STREAM p FROM o[1]",
       "LET L : INTEGER = 1.0\nLET G : Integer = 2\n" + let +
           "\nSELECT s[?L-$] STREAM o[?G] FROM s\nSELECT o$1[0] STREAM p FROM o[?L]"},
      {let + "\nSELECT * STREAM o FROM s - 3/2\nSELECT * STREAM p FROM s & 3",
       "LET R : RATIONAL = 1.5\nLET T : INTEGER = 6/2\n" + let +
           "\nSELECT * STREAM o FROM s - ?R\nSELECT * STREAM p FROM s & ?T"},
      {"DECLARE a INTEGER STREAM u, 1/10000000 TEXTFILE 'u.txt'",
       "LET R : RATIONAL = 0.0000001\nDECLARE a INTEGER STREAM u, ?R TEXTFILE 'u.txt'"},
      {device + "1/2", "LET T : RATIONAL = -0.5\n" + device + "-?T"},
  };
  for (const auto &[literal, named] : pairs) {
    SCOPED_TRACE(named);
    const std::string expected = letPlanFingerprint(literal);
    ASSERT_EQ(expected.find("parse:"), std::string::npos) << expected;
    ASSERT_EQ(expected.find("compile:"), std::string::npos) << expected;
    EXPECT_EQ(letPlanFingerprint(named), expected);
  }
  const std::string integer  = "; it takes a constant without annotation or annotated INTEGER";
  const std::string rational = "; it takes a constant without annotation or annotated INTEGER or RATIONAL";
  const std::vector<std::pair<std::string, std::string>> refusals = {
      {"LET K : DOUBLE = 3\n" + let + "\nSELECT * STREAM o FROM s > ?K",
       "line 3:27: constant ?K : DOUBLE cannot be used in time shift" + integer},
      {"LET N : UINT = 0\n" + let + "\nSELECT s[?N] STREAM o FROM s",
       "line 3:9: constant ?N : UINT cannot be used in field index" + integer},
      {"LET R : RATIONAL = 2\n" + let + "\nSELECT * STREAM o FROM s@(?R, 2)",
       "line 3:26: constant ?R : RATIONAL cannot be used in AGSE step" + integer},
      {"LET N : UINT = 1\n" + let + "\nSELECT s[?N-$] STREAM o[2] FROM s",
       "line 3:9: constant ?N : UINT cannot be used in generator index" + integer},
      {"LET W : FLOAT = 2\nDECLARE a STRING[?W] STREAM s, 1 TEXTFILE 'in.txt'",
       "line 2:17: constant ?W : FLOAT cannot be used in field size" + integer},
      {"LET F : FLOAT = 2\n" + let + "\nSELECT * STREAM o FROM s & ?F",
       "line 3:27: constant ?F : FLOAT cannot be used in interval" + rational},
      {"LET U : UINT = 2\nDECLARE a INTEGER STREAM s, ?U TEXTFILE 's.txt'",
       "line 2:28: constant ?U : UINT cannot be used in interval" + rational},
      {"LET D : DOUBLE = 1\n" + device + "?D", "line 2:56: constant ?D : DOUBLE cannot be used in TIMEOUT" + rational},
      {"LET R : RATIONAL = -1/2\n" + let + "\nSELECT * STREAM o FROM s - ?R",
       "interval ?R = -1/2 (line 3:27) must be greater than zero"},
      {"LET R : RATIONAL = -2147483648\n" + let + "\nSELECT * STREAM o FROM s - ?R",
       "interval ?R = -2147483648 (line 3:27) must be greater than zero"},
  };
  for (const auto &[rql, expected] : refusals) {
    SCOPED_TRACE(rql);
    const std::string status = letPlanStatus(rql);
    EXPECT_NE(status.find(expected), std::string::npos) << status;
    EXPECT_FALSE(isInternalCompilerError(status)) << status;
  }
}

// ---- #738: nazwy pol z `SELECT *` i odwolania po nazwie ----

namespace {
constexpr const char *kStarSources =
    "DECLARE v INTEGER, w INTEGER STREAM src, 1 TEXTFILE 'd.txt'\n"
    "DECLARE u INTEGER STREAM aux, 1 TEXTFILE 's.txt'\n";

std::vector<std::string> fieldNames(qTree &plan, const std::string &stream) {
  std::vector<std::string> names;
  for (const auto &f : plan.getQuery(stream).lSchema)
    names.push_back(f.field_.rname);
  return names;
}

/// Slot rekordu wejsciowego, ktory czyta jednotokenowy program: pole albo pierwszy token warunku reguly.
int slotOf(const std::list<token> &program) { return std::get<std::pair<std::string, int>>(program.front().getVT()).second; }
}  // namespace

// Niezalezne zapytanie, jego nazwa ani miejsce w pliku nie zmieniaja nazw pol `z` ani tego, co czyta `src_1`.
TEST(xcompiler, star_field_names_depend_only_on_their_own_query) {
  // covers: compiler.compiler.18~1
  const std::string z    = "SELECT * STREAM z FROM src\n";
  const std::string a    = "SELECT * STREAM a FROM aux\n";
  const std::string zz   = "SELECT * STREAM zz FROM aux\n";
  const std::string tail = "SELECT src_1 STREAM y FROM z\nRULE big ON z WHEN z.src_1 > 35 DO DUMP 0 TO 1\n";
  for (const std::string &queries : {z + a, a + z, zz + z, z + zz, z}) {
    SCOPED_TRACE(queries);
    qTree plan;
    ASSERT_EQ(parsePlanText(plan, kStarSources + queries + tail).status, "OK");
    ASSERT_EQ(compiler(plan).compile(), "OK");
    EXPECT_EQ(fieldNames(plan, "z"), (std::vector<std::string>{"src_0", "src_1"}));
    EXPECT_EQ(slotOf(plan.getQuery("y").lSchema.front().lProgram), 1);
    EXPECT_EQ(slotOf(plan.getQuery("z").lRules.front().condition), 1);
  }

  // Pozycja liczy sloty plaskie rekordu, wiec pole za tablica dostaje numer 3; napis to jeden slot.
  qTree arrays;
  ASSERT_EQ(parsePlanText(arrays,
                          "DECLARE t INTEGER[3], s STRING[8], n INTEGER STREAM wide, 1 TEXTFILE 'w.txt'\n"
                          "DECLARE u INTEGER STREAM aux, 1 TEXTFILE 's.txt'\n"
                          "SELECT * STREAM a FROM aux\n"
                          "SELECT * STREAM z FROM wide\n")
                .status,
            "OK");
  ASSERT_EQ(compiler(arrays).compile(), "OK");
  EXPECT_EQ(fieldNames(arrays, "z"), (std::vector<std::string>{"wide_0", "wide_1", "wide_2", "wide_3", "wide_4"}));
}

// Dwie kopie jednego zrodla maja te same nazwy pol, wiec gola nazwa nad ich suma nie wskazuje jednego pola.
TEST(xcompiler, bare_field_name_present_in_both_sources_of_a_sum_is_refused) {
  // covers: compiler.compiler.19~1
  const auto status = [](const std::string &queries) {
    qTree plan;
    const std::string parsed = parsePlanText(plan, kStarSources + queries).status;
    return parsed == "OK" ? compiler(plan).compile() : "parse: " + parsed;
  };
  const std::string copies = "SELECT * STREAM z FROM src\nSELECT * STREAM b FROM src\n";

  EXPECT_EQ(status(copies + "SELECT src_1 STREAM y FROM b+z"),
            "Stream 'y': field 'src_1' exists in both 'b' and 'z'; use 'b[1]' or 'z[1]'");
  EXPECT_EQ(status(copies + "SELECT u+src_1 STREAM y FROM aux+(b+z)"),
            "Stream 'y' has no field 'src_1' in the schema of its FROM clause");
  // Nazwa z DECLARE podlega tej samej regule; zapis z nazwa strumienia zostaje poprawny.
  const std::string twin = "DECLARE v INTEGER STREAM other, 1 TEXTFILE 'o.txt'\n";
  EXPECT_EQ(status(twin + "SELECT v STREAM y FROM src+other"),
            "Stream 'y': field 'v' exists in both 'src' and 'other'; use 'src[0]' or 'other[0]'");
  EXPECT_EQ(status(twin + "SELECT src.v, other.v, w STREAM y FROM src+other"), "OK");
  // Element tablicy: nazwa jest ta sama takze w zapisie `t[1]`.
  EXPECT_EQ(status("DECLARE n INTEGER, t INTEGER[2] STREAM p, 1 TEXTFILE 'p.txt'\n"
                   "DECLARE t INTEGER[2] STREAM q, 1 TEXTFILE 'q.txt'\n"
                   "SELECT t[1] STREAM y FROM p+q"),
            "Stream 'y': field 't' exists in both 'p' and 'q'; use 'p[2]' or 'q[1]'");
  // Substratu uzytkownik nie nazwal, wiec podpowiedz wskazuje pozycje w rekordzie FROM pod nazwa zapytania.
  EXPECT_EQ(status("SELECT w STREAM y FROM src+(src>1)"),
            "Stream 'y': field 'w' exists in both 'src' and 'STREAM_TIMEMOVE_1_src'; use 'src[1]' or 'y[3]'");
  EXPECT_EQ(status("SELECT src[1], y[3] STREAM y FROM src+(src>1)"), "OK");
  // Strumien dodany do siebie to jedno zrodlo: obie polowy rekordu sa rowne.
  EXPECT_EQ(status("SELECT v STREAM y FROM src+src"), "OK");
  // Odmowa nie zalezy od deduplikacji, ktora zastepuje substrat strumieniem `m` o tym samym programie.
  EXPECT_EQ(status("SELECT * STREAM m FROM src>1\nSELECT v STREAM y FROM m+(src>1)"),
            "Stream 'y': field 'v' exists in both 'm' and 'STREAM_TIMEMOVE_1_src'; use 'm[0]' or 'y[2]'");
  // Nad przeplotem gole nazwy odrzuca dotychczasowa bramka.
  EXPECT_NE(status(copies + "SELECT src_1 STREAM y FROM b#z").find("constituent of an interleave (#)"), std::string::npos);
}

// Ostrzezenie dostaje wylacznie odwolanie, ktore w 0.1.18 wskazywalo inne pole.
TEST(xcompiler, field_name_warnings_name_references_that_changed_since_0_1_18) {
  // covers: compiler.compiler.20~1
  const auto warnings = [](const std::string &queries) {
    qTree plan;
    const std::string parsed = parsePlanText(plan, kStarSources + queries).status;
    if (parsed != "OK") return std::vector<std::string>{"parse: " + parsed};
    compiler cm(plan);
    if (const std::string status = cm.compile(); status != "OK") return std::vector<std::string>{status};
    return cm.fieldNameWarnings();
  };
  const std::vector<std::string> none;
  const std::string az     = "SELECT * STREAM a FROM aux\nSELECT * STREAM z FROM src\n";
  const std::string advice = "; write the index to state which field is meant";

  EXPECT_EQ(warnings(az + "SELECT src_1 STREAM y FROM z"),
            (std::vector<std::string>{"stream 'y': 'src_1' reads z[1]; release 0.1.18 read z[0]" + advice}));
  // Powtorzone odwolanie daje jedno ostrzezenie, takze w oknie; zapis `z.src_1` jest osobny.
  EXPECT_EQ(warnings(az + "SELECT src_1+src_1, MAX(src_1:3), z.src_1 STREAM y FROM z"),
            (std::vector<std::string>{"stream 'y': 'src_1' reads z[1]; release 0.1.18 read z[0]" + advice,
                                      "stream 'y': 'z.src_1' reads z[1]; release 0.1.18 read z[0]" + advice}));
  EXPECT_EQ(warnings(az + "RULE big ON z WHEN z.src_1 > 35 DO DUMP 0 TO 1"),
            (std::vector<std::string>{"stream 'z', rule 'big': 'z.src_1' reads z[1]; release 0.1.18 read z[0]" + advice}));
  // Nazwe pola dziedziczy przesuniecie, a za nim substrat - ten wskazuje sie pozycja w rekordzie FROM.
  EXPECT_EQ(warnings(az + "SELECT src_1 STREAM y FROM aux+(z>1)"),
            (std::vector<std::string>{"stream 'y': 'src_1' reads y[2]; release 0.1.18 read y[1]" + advice}));

  // Bez zmiany znaczenia nie ma ostrzezenia: indeks, plan o tych samych numerach, nazwa z innego operatora.
  EXPECT_EQ(warnings(az + "SELECT z[1] STREAM y FROM z"), none);
  EXPECT_EQ(warnings("SELECT * STREAM zz FROM aux\nSELECT * STREAM z FROM src\nSELECT src_1 STREAM y FROM z"), none);
  EXPECT_EQ(warnings(az + "SELECT * STREAM s FROM z+a\nSELECT z_1 STREAM y FROM s"), none);
  EXPECT_EQ(warnings(az), none);

  // Nazwa, ktorej juz nie ma, jest odmowa z zapisem dawnego pola przez indeks.
  EXPECT_EQ(warnings(az + "SELECT src_2 STREAM y FROM z"),
            (std::vector<std::string>{
                "Stream 'y' refers to 'src_2', which names no field; release 0.1.18 read z[1] under this name"}));

  // 0.1.18 urywalo nazwe na pierwszym `$`: `p$q` czytalo pole `p` (#758). Zapisu `p$q[0]` to nie dotyczylo.
  const std::string d = "DECLARE p INTEGER, p$q INTEGER STREAM d, 1 TEXTFILE 'p.txt'\n";
  EXPECT_EQ(warnings(d + "SELECT p$q, d.p$q, p$q[0], p STREAM y FROM d"),
            (std::vector<std::string>{"stream 'y': 'p$q' reads d[1]; release 0.1.18 read d[0]" + advice,
                                      "stream 'y': 'd.p$q' reads d[1]; release 0.1.18 read d[0]" + advice}));
  EXPECT_EQ(
      warnings(d + "SELECT p$r STREAM y FROM d"),
      (std::vector<std::string>{"Stream 'y' refers to 'p$r', which names no field; release 0.1.18 read d[0] under this name"}));
  // Pola instancji generatora 0.1.18 nie czytalo po nazwie wcale, takze gdy dawna numeracja dawala mu inny numer.
  EXPECT_EQ(
      warnings("SELECT * STREAM a FROM aux\nSELECT src[$], src[0] STREAM cell[2] FROM src\nSELECT * STREAM z FROM cell[1]\n"
               "SELECT z.cell$1_1, cell$1_1 STREAM y FROM z\nSELECT cell$1.cell$1_1 STREAM t FROM cell[1]"),
      none);
}

// Plan dzialajacy oddaje dawne nazwy kopii, w ktorej kompiluje sie zapytanie ad hoc.
TEST(xcompiler, field_name_warnings_survive_into_a_recompiled_plan) {
  // covers: compiler.compiler.20~1
  qTree plan;
  ASSERT_EQ(parsePlanText(plan, std::string(kStarSources) + "SELECT * STREAM a FROM aux\nSELECT * STREAM z FROM src\n").status,
            "OK");
  ASSERT_EQ(compiler(plan).compile(), "OK");

  qTree copy(plan);
  const auto [status, keyword, stream] = parserRQLString(copy, "SELECT src_1 STREAM y FROM z");
  ASSERT_EQ(status, "OK");
  compiler cm(copy);
  ASSERT_EQ(cm.compile(), "OK");
  EXPECT_EQ(slotOf(copy.getQuery("y").lSchema.front().lProgram), 1);
  ASSERT_EQ(cm.fieldNameWarnings().size(), 1U);
  EXPECT_TRUE(cm.fieldNameWarnings().front().starts_with("stream 'y': 'src_1' reads z[1]; release 0.1.18 read z[0]"));
}

// ---- #745: substrat zastepowany strumieniem uzytkownika ----

namespace {
constexpr const char *kPairSource = "DECLARE x INTEGER, z INTEGER STREAM src2, 1 TEXTFILE 'e.txt'\n";

std::string compilePlan(qTree &plan, const std::string &queries) {
  const std::string parsed = parsePlanText(plan, std::string(kStarSources) + kPairSource + queries).status;
  return parsed == "OK" ? compiler(plan).compile() : "parse: " + parsed;
}

/// Strumienie, ktore zapytanie czyta wprost w swoim FROM.
std::vector<std::string> sourcesOf(qTree &plan, const std::string &stream) {
  std::vector<std::string> sources;
  for (const auto &t : plan.getQuery(stream).lProgram)
    if (t.getCommandID() == PUSH_STREAM) sources.push_back(t.getStr_());
  return sources;
}

/// Sloty rekordu wejsciowego, ktore czytaja kolejne pola zapytania.
std::vector<int> slotsOf(qTree &plan, const std::string &stream) {
  std::vector<int> slots;
  for (const auto &f : plan.getQuery(stream).lSchema)
    slots.push_back(slotOf(f.lProgram));
  return slots;
}
}  // namespace

// Substrat `src>1` oddaje rekord bez zmian, wiec jego miejsce moze zajac tylko strumien, ktory robi to samo.
TEST(xcompiler, substrate_is_replaced_only_by_an_exact_copy_of_its_record) {
  // covers: compiler.compiler.21~1
  using names            = std::vector<std::string>;
  const std::string tail = " STREAM m FROM src>1\nSELECT * STREAM y FROM (src>1)+aux\n";

  for (const std::string list :
       {"src[1], src[0]", "src[0], src[0]", "m[1], m[0]", "w, v", "src[0]+1, src[1]", "src[0]*1.5, src[1]"}) {
    SCOPED_TRACE(list);
    qTree plan;
    ASSERT_EQ(compilePlan(plan, "SELECT " + list + tail), "OK");
    EXPECT_EQ(sourcesOf(plan, "y"), (names{"STREAM_TIMEMOVE_1_src", "aux"}));
  }

#if RDB_OPT_DEDUP_SUBSTRATES
  const names replaced{"m", "aux"};
#else
  const names replaced{"STREAM_TIMEMOVE_1_src", "aux"};
#endif
  for (const std::string list : {"*", "src[0], src[1]", "m[0], m[1]", "v, w"}) {
    SCOPED_TRACE(list);
    qTree plan;
    ASSERT_EQ(compilePlan(plan, "SELECT " + list + tail), "OK");
    EXPECT_EQ(sourcesOf(plan, "y"), replaced);
  }

  // Tablica zajmuje tyle slotow, ile ma elementow, a napis jeden.
  qTree wide;
  ASSERT_EQ(compilePlan(wide,
                        "DECLARE t INTEGER[3], s STRING[8], n INTEGER STREAM wide, 1 TEXTFILE 'w.txt'\n"
                        "SELECT * STREAM m FROM wide>1\nSELECT * STREAM y FROM (wide>1)+aux\n"),
            "OK");
#if RDB_OPT_DEDUP_SUBSTRATES
  EXPECT_EQ(sourcesOf(wide, "y"), (names{"m", "aux"}));
#else
  EXPECT_EQ(sourcesOf(wide, "y"), (names{"STREAM_TIMEMOVE_1_wide", "aux"}));
#endif
}

// Obok kopii `m` kazde odwolanie znaczy to samo co bez niej. Przez substrat widac jego zrodla, a przez `m` nie,
// wiec samo zastapienie kopia przesuwaloby `src[0]` na drugi skladnik sumy, a `m[0]` - na pierwszy.
TEST(xcompiler, references_keep_their_slot_next_to_a_copy_of_the_substrate) {
  // covers: compiler.compiler.10~1, compiler.compiler.21~1
  const std::vector<std::pair<std::string, std::vector<int>>> cases{
      {"SELECT v, w STREAM y FROM (src>1)+aux", {0, 1}},
      {"SELECT src[1], aux[0] STREAM y FROM (src>1)+aux", {1, 2}},
      {"SELECT src[1] STREAM y FROM ((src>1)>1)+aux", {1}},
      {"SELECT src[0] STREAM y FROM (src>1)+(src>2)", {0}},
      {"SELECT m[0] STREAM y FROM (src>1)+(m>2)", {2}},
      {"SELECT m[1] STREAM y FROM ((src>1)+aux)+(m>3)", {4}},
      {"SELECT m[0], src[0] STREAM y FROM ((m>2)+(src>1))+aux", {0, 2}},
  };
  for (const std::string copy : {"SELECT * STREAM m FROM src>1\n", "SELECT src[0], src[1] STREAM m FROM src>1\n"})
    for (const auto &[query, slots] : cases) {
      SCOPED_TRACE(copy + query);
      qTree plan;
      ASSERT_EQ(compilePlan(plan, copy + query), "OK");
      EXPECT_EQ(slotsOf(plan, "y"), slots);
    }

  // Odmowa tez nie zalezy od `m`: nazwa spoza FROM nie staje sie dostepna, a skladnik przeplotu - rozroznialny.
  const auto refusal = [](const std::string &queries) {
    qTree plan;
    return compilePlan(plan, queries);
  };
  const std::string copy = "SELECT * STREAM m FROM src>1\n";
  EXPECT_NE(refusal(copy + "SELECT m[1] STREAM y FROM (src>1)+aux").find("refers to 'm', which is not in its FROM clause"),
            std::string::npos);
  EXPECT_NE(refusal(copy + "SELECT v STREAM y FROM (src>1)#(src2>2)").find("is a constituent of an interleave (#)"),
            std::string::npos);
  EXPECT_NE(refusal("SELECT * STREAM m FROM src#src2\nSELECT src[0] STREAM y FROM (src#src2)+aux")
                .find("refers to 'src', which is a constituent of an interleave (#)"),
            std::string::npos);
}

// Konsument substratu nie wie o RETENTION obcego strumienia, wiec nie moze przez nie dostac odmowy.
TEST(xcompiler, stream_with_shorter_retention_does_not_replace_a_substrate) {
  // covers: compiler.compiler.21~1
  using names = std::vector<std::string>;
  qTree declared;
  ASSERT_EQ(compilePlan(declared, "SELECT * STREAM m FROM src>1 RETENTION 2 2\nSELECT * STREAM y FROM (src>1)>6"), "OK");
  EXPECT_EQ(sourcesOf(declared, "y"), (names{"STREAM_TIMEMOVE_1_src"}));

  // Retencja z konfiguracji dotyczy `m` na dysku, a substratu w pamieci nie.
  const rdb::retention_t configured{.segments = 2, .capacity = 2};
  qTree memory;
  ASSERT_EQ(parsePlanText(memory, std::string("SUBSTRAT 'memory'\n") + kStarSources +
                                      "SELECT * STREAM m FROM src>1\nSELECT * STREAM y FROM (src>1)>6")
                .status,
            "OK");
  compiler memoryCompiler(memory);
  memoryCompiler.setDefaultRetention(configured);
  EXPECT_EQ(memoryCompiler.compile(), "OK");
  EXPECT_EQ(sourcesOf(memory, "y"), (names{"STREAM_TIMEMOVE_1_src"}));

#if RDB_OPT_DEDUP_SUBSTRATES
  // Gdy obejmuje oba tak samo, kopia nadal zastepuje substrat.
  qTree disk;
  ASSERT_EQ(
      parsePlanText(disk, std::string(kStarSources) + "SELECT * STREAM m FROM src>1\nSELECT * STREAM y FROM (src>1)+aux").status,
      "OK");
  compiler diskCompiler(disk);
  diskCompiler.setDefaultRetention(configured);
  ASSERT_EQ(diskCompiler.compile(), "OK");
  EXPECT_EQ(sourcesOf(disk, "y"), (names{"m", "aux"}));
#endif
}

// Zapytanie dolaczone droga executorsm::getAdHoc(): kompilacja kopii planu, import i kompilacja planu dzialajacego.
TEST(xcompiler, attaching_a_query_does_not_merge_it_with_the_running_plan) {
  // covers: compiler.compiler.22~1
  struct attachment {
    std::string running;
    std::string statement;
    std::string reader;
    std::string source;
  };
  const std::string products = "SELECT src[0]*src2[0], src[1]*src2[1], src[0]*src2[1], src[1]*src2[0] STREAM ";
  const std::vector<attachment> cases{
      // `m` nie ma historii, po ktora `y` siega w substracie.
      {"SELECT * STREAM y FROM (src>1)>5", "SELECT * STREAM m FROM src>1", "y", "STREAM_TIMEMOVE_1_src"},
      // Pierscien `m` powstal, zanim ktokolwiek czytal z niego glebiej.
      {"SELECT * STREAM m FROM src>1 VOLATILE", "SELECT * STREAM y FROM (src>1)>5", "y", "STREAM_TIMEMOVE_1_src"},
      // Po pierwszej kompilacji odwolania `y` sa numerami slotow, wiec porownanie nazw nie chroni go w drugiej.
      {"SELECT * STREAM m FROM src>1 VOLATILE\nSELECT src[0], src[1] STREAM y FROM (src>1)>5", "SELECT * STREAM q FROM aux>1",
       "y", "STREAM_TIMEMOVE_1_src"},
      // Nowy substrat STREAM_ADD_m_aux ma ten sam program co dzialajacy, lecz inna nazwe i zadnej historii.
      {"SELECT * STREAM m FROM src>1\nSELECT * STREAM y FROM ((src>1)+aux)>5", "SELECT * STREAM q FROM (m+aux)>5", "y",
       "STREAM_ADD_STREAM_TIMEMOVE_1_src_aux"},
      // Wspolny wezel `p` i `r` ma FROM `src+src2`, ale niesie iloczyny.
      {products + "p FROM src+src2\n" + products + "r FROM src2+src", "SELECT * STREAM q FROM (src+src2)>1", "q",
       "STREAM_ADD_src_src2"},
  };
  for (const auto &[running, statement, reader, source] : cases) {
    SCOPED_TRACE(running + " <- " + statement);
    qTree live;
    ASSERT_EQ(parsePlanText(live, std::string(kStarSources) + kPairSource + running).status, "OK");
    compiler liveCompiler(live);
    ASSERT_EQ(liveCompiler.compile(), "OK");
    std::map<std::string, std::vector<std::string>> before;
    for (const auto &q : live)
      before[q.id] = sourcesOf(live, q.id);

    qTree copy                             = live;
    const auto [status, keyword, attached] = parserRQLString(copy, statement);
    ASSERT_EQ(status, "OK");
    ASSERT_EQ(compiler(copy).compile(), "OK");
    ASSERT_FALSE(liveCompiler.importFrom(copy).empty());
    ASSERT_EQ(liveCompiler.compile(), "OK");

    for (const auto &[id, sources] : before) {
      ASSERT_TRUE(live.exists(id)) << id;
      EXPECT_EQ(sourcesOf(live, id), sources) << id;
    }
    EXPECT_EQ(sourcesOf(live, reader), (std::vector<std::string>{source}));
  }
}

// ---- #749: przyjecie planu nie zalezy od faktoryzacji przesuniec przez przeplot (R1) ----

namespace {
std::string planStatus(const std::string &queries) {
  qTree plan;
  return compilePlan(plan, queries);
}
}  // namespace

// R1 zamienia `(src>1)#(src2>1)` na `(src#src2)>2`, wiec skladowa znika z FROM. Odmowa musi zapasc wczesniej.
TEST(xcompiler, interleave_constituent_is_refused_before_the_factorization_hides_it) {
  // covers: compiler.compiler.10~1, compiler.compiler.23~1
  const std::vector<std::pair<std::string, std::string>> cases{
      {"SELECT v STREAM y FROM (src>1)#(src2>1)", "STREAM_TIMEMOVE_1_src"},
      {"SELECT v+1 STREAM y FROM (src>1)#(src2>1)", "STREAM_TIMEMOVE_1_src"},
      {"SELECT v STREAM y FROM (src>2)#(src2>2)", "STREAM_TIMEMOVE_2_src"},
      {"SELECT v STREAM y FROM (src>0)#(src2>0)", "STREAM_TIMEMOVE_0_src"},
      {"SELECT x STREAM y FROM (src>1)#(src2>1)", "STREAM_TIMEMOVE_1_src2"},
      {"SELECT v[0] STREAM y FROM (src>1)#(src2>1)", "STREAM_TIMEMOVE_1_src"},
      {"SELECT src[0] STREAM y FROM (src>1)#(src2>1)", "src"},
      {"SELECT src[0] STREAM y FROM ((src>1)#(src2>1))+aux", "src"},
      // Nazwa substratu, ktory R1 usuwa.
      {"SELECT STREAM_TIMEMOVE_1_src[0] STREAM y FROM (src>1)#(src2>1)", "STREAM_TIMEMOVE_1_src"},
      {"SELECT STREAM_TIMEMOVE_1_src[_] STREAM y FROM (src>1)#(src2>1)", "STREAM_TIMEMOVE_1_src"},
      {"SELECT STREAM_TIMEMOVE_1_src.* STREAM y FROM (src>1)#(src2>1)", "STREAM_TIMEMOVE_1_src"},
      {"SELECT STREAM_TIMEMOVE_1_src[0] STREAM y FROM ((src>1)#(src2>1))+aux", "STREAM_TIMEMOVE_1_src"},
      // Drugi konsument `src>1` niczego nie zmienia.
      {"SELECT v STREAM y FROM (src>1)#(src2>1)\nSELECT * STREAM q FROM (src>1)+aux", "STREAM_TIMEMOVE_1_src"},
      {"SELECT v STREAM y FROM (src>1)#(src2>1)\nSELECT * STREAM m FROM src>1", "STREAM_TIMEMOVE_1_src"},
  };
  for (const auto &[queries, constituent] : cases) {
    SCOPED_TRACE(queries);
    const std::string status = planStatus(queries);
    EXPECT_TRUE(status.starts_with("Stream 'y' refers to '" + constituent + "', which is a constituent of an interleave (#)."))
        << status;
  }
}

// Wezel `src#src2` jest w planie dzieki `q`, ale nie w FROM strumienia `y`. R1 nie moze go tam wstawic.
TEST(xcompiler, factorization_does_not_bring_a_named_node_into_from) {
  // covers: compiler.compiler.10~1, compiler.compiler.23~1
  const std::string node = "STREAM_HASH_src_src2";
  const std::string q    = "\nSELECT * STREAM q FROM (src#src2)>3";
  for (const std::string query : {
           "SELECT " + node + "[0] STREAM y FROM (src>1)#(src2>1)",
           "SELECT " + node + ".v STREAM y FROM (src>1)#(src2>1)",
           "SELECT " + node + "[0] STREAM y FROM ((src>1)#(src2>1))+aux",
       }) {
    SCOPED_TRACE(query);
    const std::string status = planStatus(query + q);
    EXPECT_TRUE(status.starts_with("Stream 'y' refers to '" + node + "', which is not in its FROM clause.")) << status;
  }
  // Bez `q` takiego wezla nie ma wcale.
  EXPECT_EQ(planStatus("SELECT " + node + "[0] STREAM y FROM (src>1)#(src2>1)"),
            "Stream 'y' refers to '" + node + "[0]', but there is no stream or field '" + node + "'");
  EXPECT_EQ(planStatus("SELECT " + node + "[0] STREAM y FROM (src#src2)>2"), "OK");
}

// Zapisy jednoznaczne zostaja przyjete, a R1 nadal je przepisuje.
TEST(xcompiler, factorization_still_applies_to_unambiguous_references) {
  // covers: compiler.compiler.10~1, compiler.compiler.23~1
  using names = std::vector<std::string>;
#if RDB_OPT_FACTOR_MATCHED_HASH_TIMEMOVES
  const names interleave{"STREAM_HASH_src_src2"};
#else
  const names interleave{"STREAM_TIMEMOVE_1_src", "STREAM_TIMEMOVE_1_src2"};
#endif
  const std::vector<std::pair<std::string, std::vector<int>>> cases{{"*", {0, 1}}, {"y[0]", {0}}, {"y[1], y[0]", {1, 0}}};
  for (const auto &[list, slots] : cases) {
    SCOPED_TRACE(list);
    qTree plan;
    ASSERT_EQ(compilePlan(plan, "SELECT " + list + " STREAM y FROM (src>1)#(src2>1)"), "OK");
    EXPECT_EQ(sourcesOf(plan, "y"), interleave);
    EXPECT_EQ(slotsOf(plan, "y"), slots);
  }

  // Przeplot pod innym operatorem jest calym rekordem o jednym schemacie, wiec sama nazwa pola wystarcza.
  for (const std::string from : {"(src#src2)>2", "(src#src2)+aux", "((src>1)#(src2>1))+aux", "((src>1)#(src2>1))>1"}) {
    SCOPED_TRACE(from);
    qTree plan;
    ASSERT_EQ(compilePlan(plan, "SELECT v STREAM y FROM " + from), "OK");
    EXPECT_EQ(slotsOf(plan, "y"), (std::vector<int>{0}));
  }
}

// ---- #754: przeplot skladowych o roznej liczbie pol ----

namespace {
std::string widthRefusal(const std::string &query, const std::string &lhs, int lhsFields, const std::string &rhs,
                         int rhsFields) {
  return "Stream '" + query + "' interleaves (#) '" + lhs + "' with " + std::to_string(lhsFields) + " field(s) and '" + rhs +
         "' with " + std::to_string(rhsFields) +
         "; both sides of # must have the same number of fields (every array element counts as one).";
}
}  // namespace

// Do #754 odmowe dawalo tylko `SELECT *` i sama nazwa pola skladowej. Kazda inna lista pol dochodzila do
// Descriptor::composeHashDescriptorFrom(), ktore konczy proces.
TEST(xcompiler, interleave_of_streams_with_different_field_counts_is_refused) {
  // covers: compiler.compiler.24~1
  const std::string srcAux = widthRefusal("y", "src", 2, "aux", 1);
  for (const std::string list : {"*", "src[0]", "aux[0]", "y[0]", "1", "v", "u", "src[_]", "aux[_]", "src.*", "MAX(y[0]:2)"}) {
    SCOPED_TRACE(list);
    EXPECT_EQ(planStatus("SELECT " + list + " STREAM y FROM src#aux"), srcAux);
  }

  const std::vector<std::pair<std::string, std::string>> cases{
      {"aux#src", widthRefusal("y", "aux", 1, "src", 2)},
      {"(src>1)#(aux>1)", widthRefusal("y", "STREAM_TIMEMOVE_1_src", 2, "STREAM_TIMEMOVE_1_aux", 1)},
      {"(src+aux)#src", widthRefusal("y", "STREAM_ADD_src_aux", 3, "src", 2)},
      // Przeplot w podwyrazeniu jest osobnym wezlem, a odmowa wskazuje zapytanie uzytkownika.
      {"(src#aux)>1", srcAux},
      {"(src#aux)+aux", srcAux},
      {"((src#aux)>1)+aux", srcAux},
  };
  for (const auto &[from, refusal] : cases)
    for (const std::string list : {"*", "1"}) {
      SCOPED_TRACE(list + " / " + from);
      EXPECT_EQ(planStatus("SELECT " + list + " STREAM y FROM " + from), refusal);
    }

  // Liczy sie kazdy element tablicy, a nie wpis deklaracji. Jeden wpis po obu stronach to jeszcze nie zgodnosc.
  const std::string arrays =
      "DECLARE t INTEGER[3] STREAM arr, 1 TEXTFILE 'a.txt'\nDECLARE t STRING[3] STREAM txt, 1 TEXTFILE 't.txt'\n";
  EXPECT_EQ(planStatus(arrays + "SELECT 1 STREAM y FROM arr#aux"), widthRefusal("y", "arr", 3, "aux", 1));
  EXPECT_EQ(planStatus(arrays + "SELECT 1 STREAM y FROM arr#(src+aux)"), "OK");
  EXPECT_EQ(planStatus(arrays + "SELECT 1 STREAM y FROM txt#aux"), "OK");
}

// Wezel `src#aux` maja oba zapytania: odmowa wskazuje jedno z nich, nigdy nazwe nadana przez kompilator.
TEST(xcompiler, width_refusal_names_a_query_written_by_the_user) {
  // covers: compiler.compiler.24~1
  const std::string status = planStatus("SELECT 1 STREAM y FROM (src#aux)>1\nSELECT 1 STREAM z FROM (src#aux)>2");
  EXPECT_TRUE(status == widthRefusal("y", "src", 2, "aux", 1) || status == widthRefusal("z", "src", 2, "aux", 1)) << status;
}

// W petli liczba pol skladowej nie jest ustalona, wiec odmowa o niej wprowadzalaby w blad.
TEST(xcompiler, circular_plan_is_not_reported_as_a_field_count_difference) {
  // covers: compiler.compiler.1~1, compiler.compiler.24~1
  for (const std::string queries : {
           "SELECT 1 STREAM a FROM a#src",
           "SELECT * STREAM a FROM a#src",
           "SELECT a[0] STREAM a FROM b#src\nSELECT b[0] STREAM b FROM a>1",
           "SELECT a[0] STREAM a FROM b#src\nSELECT * STREAM b FROM a>1",
           "SELECT * STREAM a FROM b#src\nSELECT * STREAM b FROM a>1",
           "SELECT b[_] STREAM a FROM b#src\nSELECT 1 STREAM b FROM a>1",
           // Petla lezy za skladowa, a nie w samym przeplocie.
           "SELECT 1 STREAM y FROM a#src\nSELECT * STREAM a FROM b>1\nSELECT * STREAM b FROM a>1",
           "SELECT 1 STREAM y FROM (a#src)>1\nSELECT * STREAM a FROM b>1\nSELECT * STREAM b FROM a>1",
       }) {
    SCOPED_TRACE(queries);
    EXPECT_EQ(planStatus(queries), "Circular dependency in stream definitions");
  }
}

TEST(xcompiler, interleave_of_equally_wide_records_is_still_accepted) {
  // covers: compiler.compiler.24~1
  for (const std::string from : {"src#src2", "(src+aux)#(aux+src)", "(src#src2)+aux", "(src@(1,1))#aux", "(src>1)#(src2>1)"}) {
    for (const std::string list : {"*", "1", "y[0]"}) {
      SCOPED_TRACE(list + " / " + from);
      EXPECT_EQ(planStatus("SELECT " + list + " STREAM y FROM " + from), "OK");
    }
  }
}

// ---- #758: odwolanie, ktorego kompilator nie rozwiazal, konczylo proces przy pierwszym rekordzie ----

namespace {
/// Czy w programie zostal token, ktory zyje tylko w czasie kompilacji. Ewaluator konczy na nim proces.
bool hasUnresolvedReference(const std::list<token> &program) {
  return std::ranges::any_of(program, [](const token &t) {
    switch (t.getCommandID()) {
      case PUSH_ID1:
      case PUSH_ID2:
      case PUSH_ID3:
      case PUSH_ID4:
      case PUSH_ID5:
      case PUSH_IDX:
      case PUSH_TSCAN:
      case PUSH_GENIDX:
        return true;
      default:
        return false;
    }
  });
}

bool hasUnresolvedReference(const query &q) {
  return std::ranges::any_of(q.lSchema, [](const field &f) { return hasUnresolvedReference(f.lProgram); }) ||
         std::ranges::any_of(q.windowGroups, [](const auto &g) { return hasUnresolvedReference(g.program); }) ||
         std::ranges::any_of(
             q.lRules, [](const rule &r) { return hasUnresolvedReference(r.condition) || hasUnresolvedReference(r.setValue); });
}
}  // namespace

// `nosuch[0]` dostawalo odmowe zawsze, a `nosuch.v` przechodzilo kompilacje.
TEST(xcompiler, dotted_reference_to_a_stream_outside_the_plan_is_refused) {
  // covers: compiler.compiler.25~1
  const std::string refusal = "Stream 'y' refers to 'nosuch.v', but there is no stream 'nosuch'";
  for (const std::string from : {"src", "src+aux", "src#src2", "src@(1,3)", "SUMC(src)"})
    for (const std::string list :
         {"nosuch.v", "nosuch.v+1", "-nosuch.v", "Sqrt(nosuch.v)", "to_string(nosuch.v:8)", "1, nosuch.v"}) {
      SCOPED_TRACE(list + " / " + from);
      EXPECT_EQ(planStatus("SELECT " + list + " STREAM y FROM " + from), refusal);
    }
  EXPECT_EQ(planStatus("SELECT src[_]+nosuch.v STREAM y FROM src"), refusal);
  EXPECT_EQ(planStatus("SELECT MIN(nosuch.v:3) STREAM y FROM src"), refusal);

  // Warunek reguly i prawa strona SET ida ta sama droga; w SET odmowa mowila dotad o nieznanym typie.
  for (const std::string rule :
       {"nosuch.v > 1 DO DUMP -1 TO 1", "y[0] > 1 AND NOT nosuch.v = 1 DO DUMP 0 TO 1", "nosuch.v > 1 DO SYSTEM 'true'",
        "y[0] > 1 DO SET ?G = nosuch.v", "y[0] > 1 DO SET ?G = to_integer(nosuch.v)+1"}) {
    SCOPED_TRACE(rule);
    EXPECT_EQ(planStatus("VAR G = 0\nSELECT v STREAM y FROM src\nRULE r ON y WHEN " + rule), refusal);
  }

  // Rodzina generatora stoi w tekscie planu, ale strumieniami sa tylko jej instancje.
  const std::string family = "SELECT src[$] STREAM cell[2] FROM src\n";
  EXPECT_EQ(planStatus(family + "SELECT cell.v STREAM y FROM cell[1]"),
            "Stream 'y' refers to 'cell.v', but 'cell' is a stream generator family, not a stream. Use the name of one "
            "instance, for example 'cell$0'.");
  EXPECT_EQ(planStatus(family + "SELECT cell$2.v STREAM y FROM cell[1]"),
            "Stream 'y' refers to 'cell$2.v', but there is no stream 'cell$2'");
}

// `$` jest zwyklym znakiem nazwy i ma go kazda instancja generatora. `cell$1.x` znaczylo pole `1` strumienia `cell`,
// a `p$q` czytalo po cichu pole `p`.
TEST(xcompiler, reference_by_name_uses_the_whole_name_with_a_dollar) {
  // covers: compiler.compiler.26~1
  const std::string dollar = "DECLARE p INTEGER, p$q INTEGER, q INTEGER STREAM d$1, 1 TEXTFILE 'p.txt'\n";
  {
    qTree plan;
    ASSERT_EQ(compilePlan(plan, dollar + "SELECT p$q, d$1.p$q, p, d$1.p, q, d$1.q, p$q[0] STREAM y FROM d$1"), "OK");
    EXPECT_EQ(slotsOf(plan, "y"), (std::vector<int>{1, 1, 0, 0, 2, 2, 1}));
  }
  EXPECT_EQ(planStatus(dollar + "SELECT d$1.p$r STREAM y FROM d$1"),
            "Stream 'y' refers to 'd$1.p$r', but stream 'd$1' has no field 'p$r'");
  EXPECT_EQ(planStatus(dollar + "SELECT r$p STREAM y FROM d$1"),
            "Stream 'y' has no field 'r$p' in the schema of its FROM clause");

  const std::string family = "SELECT src[$], src[0] STREAM cell[2] FROM src\n";
  {
    qTree plan;
    ASSERT_EQ(compilePlan(plan, family + "SELECT cell$1.cell$1_1, cell$0.cell$0_0, cell$1_0 STREAM y FROM cell[0]+cell[1]\n"
                                         "SELECT * STREAM z FROM cell[1]\n"
                                         "SELECT z.cell$1_1, cell$1_0 STREAM t FROM z\n"
                                         "SELECT v, w STREAM s$1 FROM src\n"
                                         "RULE r ON s$1 WHEN s$1.s$1_1 > 1 DO DUMP 0 TO 1"),
              "OK");
    EXPECT_EQ(slotsOf(plan, "y"), (std::vector<int>{3, 0, 2}));
    EXPECT_EQ(slotsOf(plan, "t"), (std::vector<int>{1, 0}));
    EXPECT_EQ(slotOf(plan.getQuery("s$1").lRules.front().condition), 1);
  }
  // Skladowa przeplotu wskazana przez pole dostaje te sama odmowe co `cell$1[0]`.
  for (const std::string list : {"cell$1.cell$1_0", "cell$1_0"}) {
    SCOPED_TRACE(list);
    const std::string status = planStatus(family + "SELECT " + list + " STREAM y FROM cell[0]#cell[1]");
    EXPECT_TRUE(status.starts_with("Stream 'y' refers to 'cell$1', which is a constituent of an interleave (#).")) << status;
  }
}

// `x[_]` powiela pozycje listy SELECT, a `$` to numer instancji w szablonie generatora. Regula nie ma ani jednego, ani
// drugiego, wiec oba tokeny dochodzily do ewaluatora.
TEST(xcompiler, rule_with_a_wildcard_index_or_an_instance_number_is_refused) {
  // covers: compiler.compiler.25~1
  const std::string y        = "VAR G = 0\nSELECT v, w STREAM y FROM src\nRULE r ON y WHEN ";
  const std::string cell     = "SELECT src[$] STREAM cell[2] FROM src\nRULE r ON cell WHEN ";
  const auto wildcardRefusal = [](const std::string &stream, const std::string &text) {
    return "Stream '" + stream + "': rule 'r' uses '" + text +
           "', but '[_]' expands only in a SELECT list. Refer to one element, for example '" + stream + "[0]'.";
  };
  const auto ordinalRefusal = [](const std::string &stream) {
    return "Stream '" + stream +
           "': rule 'r' uses '$', but '$' has a value only in the SELECT list and FROM clause of a stream generator.";
  };
  const std::vector<std::pair<std::string, std::string>> cases{
      {y + "y[_] > 1 DO DUMP 0 TO 1", wildcardRefusal("y", "y[_]")},
      {y + "nosuch[_] > 1 DO DUMP 0 TO 1", wildcardRefusal("y", "nosuch[_]")},
      {y + "y[0] > 1 DO SET ?G = y[_]", wildcardRefusal("y", "y[_]")},
      {cell + "cell[_] > 1 DO DUMP 0 TO 1", wildcardRefusal("cell$0", "cell[_]")},
      {y + "$ > 1 DO DUMP 0 TO 1", ordinalRefusal("y")},
      {y + "y[0] > 1 DO SET ?G = $", ordinalRefusal("y")},
      {cell + "$ > 0 DO DUMP 0 TO 1", ordinalRefusal("cell$0")},
  };
  for (const auto &[rql, refusal] : cases) {
    SCOPED_TRACE(rql);
    EXPECT_EQ(planStatus(rql), refusal);
  }
}

// Kazdy zapis odwolania w kazdym miejscu konczy sie odmowa albo planem bez nierozwiazanych tokenow. Trzeciego wyjscia nie
// ma: na takim tokenie silnik konczy proces.
TEST(xcompiler, accepted_plan_has_no_unresolved_reference) {
  // covers: compiler.compiler.25~1, compiler.compiler.26~1
  std::vector<std::string> references{"v", "u", "nosuch", "cell$1_0", "$", "1"};
  for (const std::string stream : {"src", "aux", "y", "nosuch", "cell", "cell$1", "cell$7"})
    for (const std::string suffix : {".v", ".y_0", ".cell$1_0", "[0]", "[_]", "[$]"})
      references.push_back(stream + suffix);

  const std::string sources = "VAR G = 0\nSELECT src[$] STREAM cell[2] FROM src\n";
  const std::string y       = "SELECT src[0] STREAM y FROM src\nRULE r ON y WHEN ";
  int accepted              = 0;
  for (const std::string &reference : references)
    for (const std::string &queries :
         {"SELECT " + reference + " STREAM y FROM src+cell[1]", "SELECT MIN(" + reference + ":2) STREAM y FROM src",
          y + reference + " > 1 DO DUMP 0 TO 1", y + "y[0] > 1 DO SET ?G = " + reference}) {
      SCOPED_TRACE(queries);
      qTree plan;
      if (compilePlan(plan, sources + queries) != "OK") continue;
      ++accepted;
      for (const auto &q : plan)
        EXPECT_FALSE(hasUnresolvedReference(q)) << q.id;
    }
  // Bez tej granicy zielona bylaby takze naprawa "odmawiaj zawsze".
  EXPECT_GE(accepted, 20);
}

// ---- #757: okno rekordowe czyta historie strumienia z FROM, a nie dowolnego strumienia planu ----

// Do #757 okno nad strumieniem spoza FROM przechodzilo kompilacje, choc jego historii nikt nie powiekszal. O tym, czy
// zapytanie konczylo proces, decydowala szerokosc okna albo inne zapytanie planu.
TEST(xcompiler, window_over_a_stream_outside_from_is_refused) {
  // covers: compiler.compiler.27~1
  const auto refusal = [](const std::string &stream) {
    return "Stream 'y' refers to '" + stream +
           "', which is not in its FROM clause. A field list reads only the streams named in FROM: refer to the field by its "
           "position in the record of a stream in FROM, or move the reference to a query whose FROM names '" +
           stream + "'.";
  };
  // Ten sam tekst dostaje odwolanie bez okna.
  EXPECT_EQ(planStatus("SELECT aux[0] STREAM y FROM src"), refusal("aux"));

  for (const std::string list : {"AVG(aux[0]:2)", "MIN(aux.u:2)", "MAX(aux[0]*2+1:2)", "SUMC(aux[0]+aux[0]:2)", "AVG(aux[0]:1)",
                                 "src[0]+AVG(aux[0]:2)", "AVG(src[0]:2), AVG(aux[0]:2)", "AVG(src[0]+aux[0]:2)"}) {
    SCOPED_TRACE(list);
    EXPECT_EQ(planStatus("SELECT " + list + " STREAM y FROM src"), refusal("aux"));
    // Okno w `q` powieksza historie `aux`, ale `y` nie ma z nim nic wspolnego.
    EXPECT_EQ(planStatus("SELECT " + list + " STREAM y FROM src\nSELECT AVG(aux[0]:2) STREAM q FROM aux"), refusal("aux"));
  }

  // Druga instancja tej samej rodziny jest osobnym strumieniem.
  const std::string family = "SELECT src[$] STREAM cell[2] FROM src\n";
  EXPECT_EQ(planStatus(family + "SELECT AVG(cell$0[0]:2) STREAM y FROM cell[1]"), refusal("cell$0"));

  // Zrodlo strumienia z FROM tez jest poza FROM. `m` ma ten sam program co substrat `src>1`, ale deduplikacja nie moze
  // przez to zamienic odmowy na zgode.
  const std::string copy = "SELECT * STREAM m FROM src>1\n";
  EXPECT_EQ(planStatus(copy + "SELECT AVG(src[0]:2) STREAM y FROM m"), refusal("src"));
  EXPECT_EQ(planStatus(copy + "SELECT AVG(STREAM_TIMEMOVE_1_src[0]:2) STREAM y FROM m\nSELECT * STREAM q FROM (src>1)+aux"),
            refusal("STREAM_TIMEMOVE_1_src"));
}

// Zapytanie ad hoc kompiluje zywy plan jeszcze raz. Do #757 serwer przyjmowal takie okno i oddawal same NULL.
TEST(xcompiler, window_over_a_stream_outside_from_is_refused_next_to_a_compiled_plan) {
  // covers: compiler.compiler.27~1
  qTree live;
  ASSERT_EQ(compilePlan(live, "SELECT AVG(aux[0]:2) STREAM q FROM aux"), "OK");
  const auto attach = [&live](const std::string &statement) {
    qTree copy                             = live;
    const auto [status, keyword, attached] = parserRQLString(copy, statement);
    return status == "OK" ? compiler(copy).compile() : status;
  };
  EXPECT_TRUE(attach("SELECT AVG(aux[0]:2) STREAM y FROM src")
                  .starts_with("Stream 'y' refers to 'aux', which is not in its FROM clause."));
  EXPECT_EQ(attach("SELECT AVG(aux[0]:2) STREAM y FROM aux"), "OK");
  EXPECT_EQ(attach("SELECT AVG(src[0]:2) STREAM y FROM src"), "OK");
}

TEST(xcompiler, window_over_the_stream_in_from_keeps_its_source_and_slot) {
  // covers: compiler.compiler.27~1
  const std::string family = "SELECT src[$] STREAM cell[2] FROM src\n";
  const std::vector<std::tuple<std::string, std::string, int>> cases{
      {"SELECT AVG(src[0]:2) STREAM y FROM src", "src", 0},
      {"SELECT AVG(v:2) STREAM y FROM src", "src", 0},
      {"SELECT AVG(y[0]:2) STREAM y FROM src", "src", 0},
      {"SELECT AVG(src.w:2) STREAM y FROM src", "src", 1},
      {family + "SELECT AVG(cell$1[0]:2) STREAM y FROM cell[1]", "cell$1", 0},
      {"SELECT * STREAM m FROM src>1\nSELECT AVG(m[1]:2) STREAM y FROM m\nSELECT * STREAM q FROM (src>1)+aux", "m", 1},
  };
  for (const auto &[queries, source, slot] : cases) {
    SCOPED_TRACE(queries);
    qTree plan;
    ASSERT_EQ(compilePlan(plan, queries), "OK");
    const auto &groups = plan.getQuery("y").windowGroups;
    ASSERT_EQ(groups.size(), 1u);
    EXPECT_EQ(groups.front().source, source);
    EXPECT_EQ(groups.front().slot, slot);
    EXPECT_EQ(groups.front().width, 2);
    EXPECT_GE(plan.maxCapacity.at(source), 2);
  }
  // Oba strumienie argumentu widac w FROM tylko przez strumien posredni dzialajacego planu.
  qTree live;
  ASSERT_EQ(compilePlan(live, "SELECT * STREAM q FROM (src+aux)>1"), "OK");
  const auto [status, keyword, attached] = parserRQLString(live, "SELECT AVG(src[0]+aux[0]:2) STREAM y FROM STREAM_ADD_src_aux");
  ASSERT_EQ(status, "OK");
  EXPECT_EQ(compiler(live).compile(),
            "Stream 'y' aggregates a window over an expression mixing streams 'src' and 'aux'; a window reads the history of "
            "ONE stream");
}

// ---- #747: strumien uzytkownika i strumien posredni kompilatora nie moga miec jednej nazwy ----

namespace {
std::string intermediateNameRefusal(const std::string &name) {
  return "Stream name '" + name + "' is also the name of an intermediate stream of this plan; rename the stream";
}
}  // namespace

// Do #747 `y` czytalo po cichu strumien uzytkownika zamiast `src>1`, wiec o jego wartosciach decydowalo inne zapytanie.
TEST(xcompiler, stream_named_like_an_intermediate_stream_is_refused) {
  // covers: compiler.compiler.28~1
  const std::string y = "SELECT * STREAM y FROM (src>1)+aux\n";
  for (const std::string user : {"SELECT src[1], src[0] STREAM STREAM_TIMEMOVE_1_src FROM src\n",         //
                                 "SELECT * STREAM STREAM_TIMEMOVE_1_src FROM aux\n",                      //
                                 "DECLARE a INTEGER STREAM STREAM_TIMEMOVE_1_src, 1 TEXTFILE 'x.txt'\n",  //
                                 // Kopia podwyrazenia dawala poprawne wartosci, ale regula nie ma dla niej wyjatku.
                                 "SELECT * STREAM STREAM_TIMEMOVE_1_src FROM src>1\n"}) {
    SCOPED_TRACE(user);
    EXPECT_EQ(planStatus(user + y), intermediateNameRefusal("STREAM_TIMEMOVE_1_src"));
    EXPECT_EQ(planStatus(y + user), intermediateNameRefusal("STREAM_TIMEMOVE_1_src"));
  }

  // Strumien zderza sie z podwyrazeniem wlasnego FROM. Do #747 powodem odmowy byla petla, ktorej w planie nie ma.
  EXPECT_EQ(planStatus("SELECT * STREAM STREAM_TIMEMOVE_1_src FROM (src>1)+aux"),
            intermediateNameRefusal("STREAM_TIMEMOVE_1_src"));

  // Nazwa powstaje dopiero z rozwiniecia rodziny generatora.
  EXPECT_EQ(planStatus("SELECT src[$] STREAM cell[2] FROM src\n"
                       "SELECT aux[0]+$ STREAM STREAM_TIMEMOVE_1_cell[2] FROM aux\n"
                       "SELECT * STREAM y FROM (cell[1]>1)+aux"),
            intermediateNameRefusal("STREAM_TIMEMOVE_1_cell$1"));
}

// Zapytanie ad hoc kompiluje sie razem z dzialajacym planem, ktorego strumienie posrednie sa juz skompilowane.
TEST(xcompiler, stream_named_like_an_intermediate_stream_is_refused_next_to_a_compiled_plan) {
  // covers: compiler.compiler.28~1
  const auto attach = [](const std::string &running, const std::string &statement) {
    qTree live;
    if (const std::string status = compilePlan(live, running); status != "OK") return "running plan: " + status;
    const auto [status, keyword, attached] = parserRQLString(live, statement);
    return status == "OK" ? compiler(live).compile() : status;
  };
  const std::string user = "SELECT src[1], src[0] STREAM STREAM_TIMEMOVE_1_src FROM src";
  const std::string y    = "SELECT * STREAM y FROM (src>1)+aux";
  EXPECT_EQ(attach(user, y), intermediateNameRefusal("STREAM_TIMEMOVE_1_src"));
  // Import pomija nazwe, ktora plan juz ma, wiec bez odmowy klient dostawal sukces, a strumien nie powstawal.
  EXPECT_EQ(attach(y, user), intermediateNameRefusal("STREAM_TIMEMOVE_1_src"));

  // Nazwa bez strumienia posredniego jest wolna, a powtorzone podwyrazenie dalej trafia na dzialajacy strumien posredni.
  EXPECT_EQ(attach("SELECT * STREAM y FROM src>1", user), "OK");
  EXPECT_EQ(attach(y, "SELECT * STREAM q FROM (src>1)+src"), "OK");

#if RDB_OPT_SHARE_EQUIVALENT_SELECTS
  // Wspolny wezel rownowaznych SELECT tez jest strumieniem posrednim dzialajacego planu.
  EXPECT_EQ(attach("SELECT src[0]*aux[0] STREAM p FROM src+aux\nSELECT src[0]*aux[0] STREAM r FROM src+aux",
                   "SELECT * STREAM STREAM_SELECT_p FROM src"),
            intermediateNameRefusal("STREAM_SELECT_p"));
#endif
}

TEST(xcompiler, stream_named_by_the_compiler_convention_is_accepted_without_a_collision) {
  // covers: compiler.compiler.28~1
  const std::string user = "SELECT src[1], src[0] STREAM STREAM_TIMEMOVE_1_src FROM src\n";
  for (const std::string &queries :
       {// Zaden strumien posredni nie powstaje.
        user, user + "SELECT * STREAM y FROM STREAM_TIMEMOVE_1_src", user + "SELECT * STREAM y FROM src>1",
        // Powstaje inny.
        user + "SELECT * STREAM y FROM (src>2)+aux", user + "SELECT * STREAM y FROM (STREAM_TIMEMOVE_1_src>1)+aux",
        // Faktoryzacja nie sklada wezla o zajetej nazwie (`collide_user` w it_optimizer_ablation).
        std::string("SELECT * STREAM STREAM_HASH_src_src2 FROM src#src2\nSELECT * STREAM y FROM (src>1)#(src2>1)")}) {
    SCOPED_TRACE(queries);
    EXPECT_EQ(planStatus(queries), "OK");
  }
}

// ---- #763: dwie definicje uzytkownika nie moga miec jednej nazwy ----

namespace {
std::string repeatedNameRefusal(const std::string &name) {
  return "Stream '" + name + "' is defined more than once in this plan; rename one of the definitions";
}
}  // namespace

// Do #763 plan przechodzil, a dzialala tylko jedna z dwoch definicji.
TEST(xcompiler, stream_defined_twice_is_refused) {
  // covers: compiler.compiler.29~1
  const std::string aux = "DECLARE k INTEGER STREAM aux, 1 TEXTFILE 'x.txt'\n";
  for (const auto &[name, first, second] : std::vector<std::array<std::string, 3>>{
           {"y", "SELECT src[0] STREAM y FROM src\n", "SELECT src[1] STREAM y FROM src\n"},
           {"y", "SELECT src[0] STREAM y FROM src\n", "SELECT * STREAM y FROM (src>1)+aux\n"},
           // Rowne definicje tez sa bledem: regula nie zalezy od ich tresci.
           {"y", "SELECT src[0] STREAM y FROM src\n", "SELECT src[0] STREAM y FROM src\n"},
           // Druga definicja `aux` i `src` stoi w zrodlach dopisywanych przez compilePlan().
           {"aux", aux, "SELECT src[0] STREAM z FROM src\n"},
           {"aux", "SELECT src[0] STREAM aux FROM src\n", "SELECT * STREAM z FROM src+aux\n"},
           // Do #763 powodem odmowy byla petla, ktorej w planie nie ma.
           {"src", "SELECT src[0] STREAM src FROM src\n", "SELECT src[0] STREAM z FROM src\n"},
       }) {
    SCOPED_TRACE(first + second);
    EXPECT_EQ(planStatus(first + second), repeatedNameRefusal(name));
    EXPECT_EQ(planStatus(second + first), repeatedNameRefusal(name));
  }
}

TEST(xcompiler, repeated_directive_and_family_next_to_its_namesake_are_accepted) {
  // covers: compiler.compiler.29~1
  for (const std::string queries : {
           // Dyrektywa stoi w planie jako wezel, ale nie jest strumieniem.
           "SUBSTRAT 'memory'\nSUBSTRAT 'memory'\nSELECT src[0] STREAM y FROM src",
           // Rodzina daje `cell$0` i `cell$1`, wiec nazwa `cell` jest wolna.
           "SELECT src[$] STREAM cell[2] FROM src\nSELECT src[0] STREAM cell FROM src",
           // Dwa rowne podwyrazenia to dwa substraty o jednej nazwie, a nie dwie definicje uzytkownika.
           "SELECT * STREAM y FROM (src>1)+aux\nSELECT * STREAM z FROM (src>1)+src2",
       }) {
    SCOPED_TRACE(queries);
    EXPECT_EQ(planStatus(queries), "OK");
  }
}

// ---- #756: `X.*` znaczy pola strumienia X, a nie caly rekord FROM ----

// Do #756 nazwy przed `.*` nikt nie czytal, wiec kazdy z tych zapisow oddawal wszystkie pola FROM.
TEST(xcompiler, qualified_star_keeps_only_the_fields_of_the_named_stream) {
  // covers: compiler.compiler.30~1
  using names              = std::vector<std::string>;
  using slots              = std::vector<int>;
  const std::string family = "SELECT src[$], src[0] STREAM cell[2] FROM src\n";
  const std::vector<std::tuple<std::string, std::string, names, slots>> cases{
      {"src", "src+aux", {"src_0", "src_1"}, {0, 1}},
      {"aux", "src+aux", {"aux_0"}, {2}},
      {"src", "aux+src", {"src_0", "src_1"}, {1, 2}},
      {"src2", "src+src2+aux", {"src2_0", "src2_1"}, {2, 3}},
      {"aux", "(src+aux)>1", {"aux_0"}, {2}},
      {"src", "(src>1)+aux", {"src_0", "src_1"}, {0, 1}},
      {"STREAM_TIMEMOVE_1_src", "aux+(src>1)", {"STREAM_TIMEMOVE_1_src_0", "STREAM_TIMEMOVE_1_src_1"}, {1, 2}},
      {"src", "aux+(src@(1,3))", {"src_0", "src_1", "src_2"}, {1, 2, 3}},
      {"cell$1", "cell[0]+cell[1]", {"cell$1_0", "cell$1_1"}, {2, 3}},
      // Powtorzona nazwa wskazuje pierwsze wystapienie, tak jak `src[0]`.
      {"src", "src+src", {"src_0", "src_1"}, {0, 1}},
      {"src", "src+(src#src2)", {"src_0", "src_1"}, {0, 1}},
      {"aux", "(src#src2)+aux", {"aux_0"}, {2}},
  };
  for (const auto &[stream, from, expectedNames, expectedSlots] : cases) {
    SCOPED_TRACE(stream + ".* FROM " + from);
    qTree plan;
    ASSERT_EQ(compilePlan(plan, family + "SELECT " + stream + ".* STREAM y FROM " + from), "OK");
    EXPECT_EQ(fieldNames(plan, "y"), expectedNames);
    EXPECT_EQ(slotsOf(plan, "y"), expectedSlots);

    qTree byIndex;
    ASSERT_EQ(compilePlan(byIndex, family + "SELECT " + stream + "[_] STREAM y FROM " + from), "OK");
    EXPECT_EQ(slotsOf(byIndex, "y"), expectedSlots);
  }
}

// Pole zachowuje typ i dlugosc, a tablica rozwija sie na elementy.
TEST(xcompiler, qualified_star_keeps_the_shape_of_the_fields) {
  // covers: compiler.compiler.30~1
  qTree plan;
  ASSERT_EQ(compilePlan(plan,
                        "DECLARE d DOUBLE, t INTEGER[2], s STRING[5] STREAM mix, 1 TEXTFILE 'm.txt'\n"
                        "SELECT mix.* STREAM y FROM src+mix"),
            "OK");
  EXPECT_EQ(fieldNames(plan, "y"), (std::vector<std::string>{"mix_0", "mix_1", "mix_2", "mix_3"}));
  EXPECT_EQ(slotsOf(plan, "y"), (std::vector<int>{2, 3, 4, 5}));
  std::vector<rdb::descFld> types;
  for (const auto &f : plan.getQuery("y").lSchema)
    types.push_back(f.field_.rtype);
  EXPECT_EQ(types, (std::vector<rdb::descFld>{rdb::DOUBLE, rdb::INTEGER, rdb::INTEGER, rdb::STRING}));
  EXPECT_EQ(plan.getQuery("y").descriptorStorage().getSizeInBytes(), 8U + 4U + 4U + 5U);
}

// Nazwa wlasna zapytania i strumien, ktory sam wypelnia rekord FROM, daja to samo co `*` - razem z nazwami pol.
TEST(xcompiler, qualified_star_over_the_whole_record_equals_the_bare_star) {
  // covers: compiler.compiler.30~1
  const std::string m = "SELECT * STREAM m FROM src+aux\n";
  for (const auto &[stream, from] : std::vector<std::pair<std::string, std::string>>{
           {"src", "src"},
           {"src", "src>1"},
           {"src", "src-2"},
           {"src", "src&2"},
           {"src", "src@(1,3)"},
           {"src", "SUMC(src)"},
           {"m", "m"},
           {"y", "src"},
           {"y", "src+aux"},
           {"y", "(src+aux)@(1,4)"},
           {"y", "src#src2"},
       }) {
    SCOPED_TRACE(stream + ".* FROM " + from);
    qTree qualified;
    qTree bare;
    ASSERT_EQ(compilePlan(qualified, m + "SELECT " + stream + ".* STREAM y FROM " + from), "OK");
    ASSERT_EQ(compilePlan(bare, m + "SELECT * STREAM y FROM " + from), "OK");
    EXPECT_EQ(fieldNames(qualified, "y"), fieldNames(bare, "y"));
    EXPECT_EQ(slotsOf(qualified, "y"), slotsOf(bare, "y"));
  }
}

TEST(xcompiler, qualified_star_over_a_stream_without_own_fields_in_from_is_refused) {
  // covers: compiler.compiler.30~1
  // Te same odmowy dostaje zapis przez indeks albo przez pole.
  for (const std::string from : {"src", "src>1", "src#src2", "src@(1,3)", "src+src2"}) {
    SCOPED_TRACE(from);
    const std::string outside = planStatus("SELECT aux.* STREAM y FROM " + from);
    EXPECT_TRUE(outside.starts_with("Stream 'y' refers to 'aux', which is not in its FROM clause.")) << outside;
    EXPECT_EQ(outside, planStatus("SELECT aux[0] STREAM y FROM " + from));
    EXPECT_EQ(planStatus("SELECT nosuch.* STREAM y FROM " + from),
              "Stream 'y' refers to 'nosuch.*', but there is no stream 'nosuch'");
  }
  // Zrodla strumienia `m` nie sa w FROM zapytania, ktore czyta `m`. Kopia `src>1` nie zmienia tego przez deduplikacje.
  EXPECT_TRUE(planStatus("SELECT * STREAM m FROM src+aux\nSELECT src.* STREAM y FROM m")
                  .starts_with("Stream 'y' refers to 'src', which is not in its FROM clause."));
  EXPECT_TRUE(planStatus("SELECT * STREAM m FROM src>1\nSELECT m.* STREAM y FROM (src>1)+aux")
                  .starts_with("Stream 'y' refers to 'm', which is not in its FROM clause."));

  const std::string family = "SELECT src[$] STREAM cell[2] FROM src\n";
  EXPECT_EQ(planStatus(family + "SELECT cell.* STREAM y FROM cell[1]"),
            "Stream 'y' refers to 'cell.*', but 'cell' is a stream generator family, not a stream. Use the name of one "
            "instance, for example 'cell$0'.");
  EXPECT_TRUE(planStatus(family + "SELECT cell$0.* STREAM y FROM cell[1]")
                  .starts_with("Stream 'y' refers to 'cell$0', which is not in its FROM clause."));

  // Okno i reduktor nad suma mieszaja pola obu skladnikow.
  for (const std::string from : {"(src+aux)@(1,4)", "SUMC(src+aux)"}) {
    SCOPED_TRACE(from);
    EXPECT_EQ(planStatus("SELECT aux.* STREAM y FROM " + from),
              "Stream 'y' uses 'aux.*', but 'aux' contributes no contiguous block of fields to its FROM clause. Refer to a "
              "stream that stands in FROM, or give the sub-expression a query of its own.");
  }
}

// Wlasny komunikat tych planow ma pierwszenstwo przed nowymi odmowami.
TEST(xcompiler, qualified_star_leaves_interleave_and_cycle_refusals_unchanged) {
  // covers: compiler.compiler.23~1, compiler.compiler.30~1
  for (const std::string from : {"src#src2", "(src#src2)+aux", "(src#src2)>2", "(src#src2)@(1,4)", "(src>1)#(src2>1)"}) {
    SCOPED_TRACE(from);
    const std::string status = planStatus("SELECT src.* STREAM y FROM " + from);
    EXPECT_TRUE(status.starts_with("Stream 'y' refers to 'src', which is a constituent of an interleave (#).")) << status;
    EXPECT_EQ(status, planStatus("SELECT src[0] STREAM y FROM " + from));
  }
  for (const std::string from : {"z+aux", "(z+aux)>1", "(z+aux)@(1,5)"}) {
    SCOPED_TRACE(from);
    EXPECT_EQ(planStatus("SELECT * STREAM z FROM (y+src)>1\nSELECT z.* STREAM y FROM " + from),
              "Circular dependency in stream definitions");
  }
  EXPECT_EQ(planStatus("SELECT y.* STREAM y FROM y"),
            "Stream 'y' reads itself in its FROM clause; a stream cannot be its own producer");
}

// `src.*` nad `aux+src` nazywalo w 0.1.18 pola `src_1` i `src_2`, wiec `src_1` wskazuje teraz inne pole (#738).
TEST(xcompiler, qualified_star_warns_when_a_field_name_changed_its_meaning) {
  // covers: compiler.compiler.20~1, compiler.compiler.30~1
  const std::string z = std::string(kStarSources) + "SELECT src.* STREAM z FROM aux+src\n";
  const auto compiled = [&z](const std::string &reference) {
    qTree plan;
    const std::string parsed = parsePlanText(plan, z + "SELECT " + reference + " STREAM y FROM z").status;
    if (parsed != "OK") return std::pair{parsed, std::vector<std::string>{}};
    compiler cm(plan);
    std::string status = cm.compile();
    return std::pair{std::move(status), cm.fieldNameWarnings()};
  };
  const std::vector<std::string> none;
  EXPECT_EQ(compiled("src_1"),
            (std::pair{std::string("OK"), std::vector<std::string>{"stream 'y': 'src_1' reads z[1]; release 0.1.18 read z[0]; "
                                                                   "write the index to state which field is meant"}}));
  EXPECT_EQ(compiled("src_0"), (std::pair{std::string("OK"), none}));
  EXPECT_EQ(compiled("src_2").first,
            "Stream 'y' refers to 'src_2', which names no field; release 0.1.18 read z[1] under this name");
}

// Zapytanie ad hoc kompiluje kopie zywego planu, w ktorym `*` jest juz rozwiniete.
TEST(xcompiler, qualified_star_follows_the_same_rules_next_to_a_compiled_plan) {
  // covers: compiler.compiler.30~1
  qTree live;
  ASSERT_EQ(compilePlan(live, "SELECT aux.* STREAM q FROM src+aux\nSELECT * STREAM m FROM src"), "OK");
  const auto attach = [&live](qTree &copy, const std::string &statement) {
    copy                                   = live;
    const auto [status, keyword, attached] = parserRQLString(copy, statement);
    return status == "OK" ? compiler(copy).compile() : status;
  };
  qTree copy;
  ASSERT_EQ(attach(copy, "SELECT aux.* STREAM y FROM m+aux"), "OK");
  EXPECT_EQ(fieldNames(copy, "y"), (std::vector<std::string>{"aux_0"}));
  EXPECT_EQ(slotsOf(copy, "y"), (std::vector<int>{2}));
  EXPECT_EQ(fieldNames(copy, "q"), (std::vector<std::string>{"aux_0"}));
  EXPECT_TRUE(
      attach(copy, "SELECT aux.* STREAM y FROM m").starts_with("Stream 'y' refers to 'aux', which is not in its FROM clause."));
  EXPECT_EQ(attach(copy, "SELECT nosuch.* STREAM y FROM m"), "Stream 'y' refers to 'nosuch.*', but there is no stream 'nosuch'");
}

// ---- #748: zapytanie ad hoc powtarza podwyrazenie, ktorego program przepisala optymalizacja ----

namespace {
struct attachOutcome {
  std::string status;
  std::set<std::string> added;
};

/// Droga executorsm::getAdHoc(): kompilacja kopii planu, import nowych wezlow i kompilacja planu dzialajacego.
attachOutcome attachTo(qTree &live, compiler &liveCompiler, const std::string &statement) {
  qTree copy                             = live;
  const auto [status, keyword, attached] = parserRQLString(copy, statement);
  if (status != "OK") return {.status = "parse: " + status, .added = {}};
  if (const std::string response = compiler(copy).compile(); response != "OK") return {.status = response, .added = {}};
  const auto added = liveCompiler.importFrom(copy);
  return {.status = liveCompiler.compile(), .added = {added.begin(), added.end()}};
}

std::map<std::string, std::string> programsOf(qTree &plan) {
  std::map<std::string, std::string> programs;
  for (auto &q : plan)
    programs[q.id] = fromProgram(q);
  return programs;
}

const std::string kCopyOfShift  = "SELECT * STREAM m FROM src>1\n";
const std::string kDoubleShift  = "SELECT * STREAM y FROM ((src>1)>1)+aux\n";
const std::string kShiftedPair  = "SELECT * STREAM y FROM ((src>1)#(src2>1))+aux\n";
const std::string kTripleShift  = "SELECT * STREAM y FROM (((src>1)>1)>5)+aux\n";
const std::string kShiftOfCopy  = "SELECT * STREAM p FROM ((m>1)>3)+aux\n";
const std::string kDoubleShiftN = "STREAM_TIMEMOVE_1_STREAM_TIMEMOVE_1_src";
}  // namespace

// Zapytanie czyta z wezla, ktory juz dziala. Nowy jest tylko strumien uzytkownika, a dzialajace programy sie nie zmieniaja.
TEST(xcompiler, attached_query_reads_the_running_substrate_of_a_repeated_subexpression) {
  // covers: compiler.compiler.31~1
  using names = std::vector<std::string>;
  using added = std::set<std::string>;
  struct attachment {
    std::string running;
    std::string statement;
    std::string stream;
    names sources;
    std::vector<int> slots;
    added created;
  };
  const std::string twice = "STREAM_ADD_" + kDoubleShiftN + "_" + kDoubleShiftN;
#if RDB_OPT_DEDUP_SUBSTRATES
  const added shifted{"STREAM_TIMEMOVE_1_src", "q"};
#else
  const added shifted{"q"};  // `src>1` dziala dalej, bo `m` go nie zastapilo
#endif
#if RDB_OPT_FACTOR_MATCHED_HASH_TIMEMOVES
  const added factored{"q"};
#else
  const added factored{"STREAM_HASH_STREAM_TIMEMOVE_1_src_STREAM_TIMEMOVE_1_src2", "q"};
#endif
  const std::vector<attachment> cases{
      {kCopyOfShift + kDoubleShift, "SELECT * STREAM q FROM ((src>1)>1)+aux", "q", {kDoubleShiftN, "aux"}, {0, 1, 2}, {"q"}},
      {kDoubleShift + kCopyOfShift, "SELECT * STREAM q FROM ((src>1)>1)+aux", "q", {kDoubleShiftN, "aux"}, {0, 1, 2}, {"q"}},
      {kCopyOfShift + kDoubleShift,
       "SELECT * STREAM q FROM ((src>1)>1)+src2",
       "q",
       {kDoubleShiftN, "src2"},
       {0, 1, 2, 3},
       {"q"}},
      {kCopyOfShift + kDoubleShift, "SELECT * STREAM q FROM (src>1)>1", "q", {"STREAM_TIMEMOVE_1_src"}, {0, 1}, shifted},
      // Nazwy znacza to, co w zapisanym podwyrazeniu, choc dzialajacy wezel czyta z `m`.
      {kCopyOfShift + kDoubleShift,
       "SELECT src[0], w, u STREAM q FROM ((src>1)>1)+aux",
       "q",
       {kDoubleShiftN, "aux"},
       {0, 1, 2},
       {"q"}},
      {kCopyOfShift + kDoubleShift, "SELECT src.* STREAM q FROM aux+((src>1)>1)", "q", {"aux", kDoubleShiftN}, {1, 2}, {"q"}},
      {kCopyOfShift + kDoubleShift,
       "SELECT " + kDoubleShiftN + "[1] STREAM q FROM ((src>1)>1)+aux",
       "q",
       {kDoubleShiftN, "aux"},
       {1},
       {"q"}},
      // To samo podwyrazenie dwa razy w jednym zapytaniu i w rodzinie generatora.
      {kCopyOfShift + kDoubleShift,
       "SELECT * STREAM q FROM (((src>1)>1)+((src>1)>1))+aux",
       "q",
       {twice, "aux"},
       {0, 1, 2, 3, 4},
       {twice, "q"}},
      {kCopyOfShift + kDoubleShift,
       "SELECT src[$] STREAM cell[2] FROM ((src>1)>1)+aux",
       "cell$1",
       {kDoubleShiftN, "aux"},
       {1},
       {"cell$0", "cell$1"}},
      // Program przepisala faktoryzacja przeplotu: kopii `m` w planie nie ma.
      {kShiftedPair,
       "SELECT * STREAM q FROM ((src>1)#(src2>1))+aux",
       "q",
       {"STREAM_HASH_STREAM_TIMEMOVE_1_src_STREAM_TIMEMOVE_1_src2", "aux"},
       {0, 1, 2},
       {"q"}},
      // Wezel `(src>1)#(src2>1)` utworzyla dla `y` faktoryzacja i sama go przepisala na `(src#src2)>2`.
      {"SELECT * STREAM y FROM ((src>1)>1)#((src2>1)>1)",
       "SELECT * STREAM q FROM ((src>1)#(src2>1))+aux",
       "q",
       {"STREAM_HASH_STREAM_TIMEMOVE_1_src_STREAM_TIMEMOVE_1_src2", "aux"},
       {0, 1, 2},
       factored},
      // Substrat `(src>1)>1` ustapil miejsca substratowi `m>1`, wiec przepisany jest wezel nad nim.
      {kCopyOfShift + kTripleShift + kShiftOfCopy,
       "SELECT * STREAM q FROM (((src>1)>1)>5)+aux",
       "q",
       {"STREAM_TIMEMOVE_5_" + kDoubleShiftN, "aux"},
       {0, 1, 2},
       {"q"}},
  };
  for (const auto &[running, statement, stream, sources, slots, created] : cases) {
    SCOPED_TRACE(running + "<- " + statement);
    qTree live;
    ASSERT_EQ(parsePlanText(live, std::string(kStarSources) + kPairSource + running).status, "OK");
    compiler liveCompiler(live);
    ASSERT_EQ(liveCompiler.compile(), "OK");
    const auto before = programsOf(live);

    const auto outcome = attachTo(live, liveCompiler, statement);
    ASSERT_EQ(outcome.status, "OK");
    EXPECT_EQ(outcome.added, created);
    EXPECT_EQ(sourcesOf(live, stream), sources);
    EXPECT_EQ(slotsOf(live, stream), slots);
    const auto after = programsOf(live);
    for (const auto &[id, program] : before)
      EXPECT_EQ(after.at(id), program) << id;
  }
}

// Kolejne dolaczenie widzi wezly dodane przez poprzednie tak samo jak wezly planu startowego.
TEST(xcompiler, repeated_subexpression_is_recognised_after_an_earlier_attachment) {
  // covers: compiler.compiler.31~1
  using added = std::set<std::string>;
  qTree live;
  ASSERT_EQ(parsePlanText(live, std::string(kStarSources) + kPairSource + kCopyOfShift).status, "OK");
  compiler liveCompiler(live);
  ASSERT_EQ(liveCompiler.compile(), "OK");
  const auto first = attachTo(live, liveCompiler, "SELECT * STREAM q FROM ((src>1)#(src2>1))+aux");
  ASSERT_EQ(first.status, "OK");
  EXPECT_TRUE(first.added.contains("STREAM_HASH_STREAM_TIMEMOVE_1_src_STREAM_TIMEMOVE_1_src2"));
  for (const std::string name : {"q2", "q3"}) {
    const auto next = attachTo(live, liveCompiler, "SELECT * STREAM " + name + " FROM ((src>1)#(src2>1))+src2");
    ASSERT_EQ(next.status, "OK");
    EXPECT_EQ(next.added, added{name});
  }
}

// Odmowa nie zalezy od tego, czy podwyrazenie juz dziala: `m` nie wchodzi do FROM, a skladowej przeplotu nie widac.
TEST(xcompiler, repeated_subexpression_does_not_widen_the_names_of_from) {
  // covers: compiler.compiler.31~1
  const auto refusal = [](const std::string &running, const std::string &statement) {
    qTree live;
    const std::string status = compilePlan(live, running);
    if (status != "OK") return "running: " + status;
    compiler liveCompiler(live);
    return attachTo(live, liveCompiler, statement).status;
  };
  EXPECT_TRUE(refusal(kCopyOfShift + kDoubleShift, "SELECT m[0] STREAM q FROM ((src>1)>1)+aux")
                  .starts_with("Stream 'q' refers to 'm', which is not in its FROM clause."));
  EXPECT_TRUE(refusal(kShiftedPair, "SELECT src[0] STREAM q FROM ((src>1)#(src2>1))+aux")
                  .starts_with("Stream 'q' refers to 'src', which is a constituent of an interleave (#)."));
}

// Rowna nazwa nie wystarcza (#474): `A_B + C` i `A + B_C` daja STREAM_ADD_A_B_C przy roznych programach.
TEST(xcompiler, colliding_substrate_names_stay_refused_next_to_a_running_plan) {
  // covers: compiler.compiler.5~1, compiler.compiler.31~1
  const std::string sources =
      "DECLARE v INTEGER STREAM A_B, 1 TEXTFILE 'ab.txt'\nDECLARE v INTEGER STREAM C, 1 TEXTFILE 'c.txt'\n"
      "DECLARE v INTEGER STREAM A, 1 TEXTFILE 'a.txt'\nDECLARE v INTEGER STREAM B_C, 1 TEXTFILE 'bc.txt'\n";
  // Z kopia `m` nazwa STREAM_ADD_A_B_C jest w dzialajacym planie wolna, a rozne sa dopiero wezly nad nia.
  for (const std::string copy : {"", "SELECT * STREAM m FROM A_B+C\n"}) {
    SCOPED_TRACE(copy);
    qTree live;
    ASSERT_EQ(compilePlan(live, sources + copy + "SELECT * STREAM y FROM ((A_B+C)>1)+aux"), "OK");
    compiler liveCompiler(live);
    const std::string refused = attachTo(live, liveCompiler, "SELECT * STREAM q FROM ((A+B_C)>1)+aux").status;
    EXPECT_TRUE(refused.starts_with("Substrate name '") && refused.ends_with("' denotes two different programs")) << refused;
    EXPECT_FALSE(live.exists("q"));
    EXPECT_EQ(attachTo(live, liveCompiler, "SELECT * STREAM q FROM ((A_B+C)>1)+aux").status, "OK");
  }
}

// Druga kompilacja nie przepisuje ani nie usuwa wezlow, ktore dzialaja, takze gdy warunki optymalizacji zachodza dopiero w niej.
TEST(xcompiler, attaching_a_query_leaves_running_programs_to_themselves) {
  // covers: compiler.compiler.22~1, compiler.compiler.31~1
  const std::vector<std::pair<std::string, std::string>> cases{
      // `k` nazywa wezel przeplotu, wiec faktoryzacja omija `y`. W drugiej kompilacji nazwy juz nie ma, jest numer slotu.
      {"SELECT * STREAM y FROM (src>5)#(src2>5)\nSELECT STREAM_HASH_src_src2[0] STREAM k FROM (src#src2)>1",
       "SELECT * STREAM q FROM aux>1"},
      // Po zwinieciu stalych instancje rodziny licza to samo. Wspolny SELECT sprzata substraty bez konsumentow, a wezel
      // z faktoryzacji czeka na oddanie programu.
      {kShiftedPair, "SELECT aux[0]*2+($-$) STREAM cell[2] FROM ((src>1)#(src2>1))+aux"},
      // Faktoryzacja nowego przeplotu usuwa przesuniecia bez konsumentow, a `m>1` czyta juz tylko wezel, ktory czeka na
      // oddanie programu: powstal z `((aux>1)>1)+((src>1)>1)`, a dziala jako `((aux>1)>1)+(m>1)`.
      {kCopyOfShift + "SELECT * STREAM AA FROM aux>1\nSELECT * STREAM y FROM (((aux>1)>1)+((src>1)>1))+src2\n"
                      "SELECT * STREAM p FROM ((AA>1)+(m>1))+src2",
       "SELECT * STREAM q FROM (((aux>1)>1)+((src>1)>1))+((m>1)#(src2>1))"},
  };
  for (const auto &[running, statement] : cases) {
    SCOPED_TRACE(running + "<- " + statement);
    qTree live;
    ASSERT_EQ(compilePlan(live, running), "OK");
    const auto before = programsOf(live);
    compiler liveCompiler(live);
    ASSERT_EQ(attachTo(live, liveCompiler, statement).status, "OK");
    const auto after = programsOf(live);
    for (const auto &[id, program] : before) {
      ASSERT_TRUE(after.contains(id)) << id;
      EXPECT_EQ(after.at(id), program) << id;
    }
  }
}

// Nowy przeplot przechodzi faktoryzacje do konca, choc przesuniecia, z ktorych powstaje, juz dzialaja.
TEST(xcompiler, attached_query_is_factored_like_in_the_startup_plan) {
  // covers: compiler.compiler.10~1, compiler.compiler.31~1
  const std::string running   = "SELECT * STREAM p FROM ((src>1)>1)+aux\nSELECT * STREAM r FROM ((src2>1)>1)+aux\n";
  const std::string statement = "SELECT * STREAM q FROM ((src>1)>1)#((src2>1)>1)";
  qTree startup;
  ASSERT_EQ(compilePlan(startup, running + statement), "OK");
  qTree live;
  ASSERT_EQ(compilePlan(live, running), "OK");
  compiler liveCompiler(live);
  ASSERT_EQ(attachTo(live, liveCompiler, statement).status, "OK");
  EXPECT_EQ(programsOf(live), programsOf(startup));
}

// ---- #764: odwolanie czyta tylko pola swojego strumienia w rekordzie FROM ----

namespace {
const std::string kArraySource = "DECLARE t INTEGER[3], z INTEGER STREAM mix, 1 TEXTFILE 'm.txt'\n";

std::string noBlock(const std::string &reference, const std::string &stream) {
  return "Stream 'y' uses '" + reference + "', but '" + stream +
         "' contributes no contiguous block of fields to its FROM clause. Refer to a stream that stands in FROM, or give the "
         "sub-expression a query of its own.";
}
}  // namespace

// Do #764 z tych zapisow odmowe dostawaly tylko `X[_]` i `X.*`, i to nie wtedy, gdy okno mialo tyle pozycji, ile pol ma suma.
// Pozostale czytaly cudze pole albo konczyly proces na slocie spoza rekordu.
TEST(xcompiler, fields_mixed_by_a_window_or_a_reducer_are_refused_in_every_notation) {
  // covers: compiler.compiler.32~1
  for (const std::string from :
       {"SUMC(src+aux)", "(src+aux).max", "(src+aux)@(1,1)", "(src+aux)@(1,2)", "(src+aux)@(1,3)", "(src+aux)@(1,4)",
        "(src+aux)@(1,-3)", "((src+aux)>1)@(1,3)", "((src+aux)@(1,3))>1", "((src+aux)@(1,3))+src2", "SUMC((src+aux)@(1,3))",
        "(SUMC(src)+aux)@(1,2)", "SUMC((src>1)+(aux>1))",
        // Pozycje wyznacza pierwsze wystapienie, wiec drugie, niezmieszane, jej nie ratuje.
        "SUMC(src+aux)+((src+aux)>1)"}) {
    for (const std::string reference : {"src[0]", "src[1]", "src.v", "src[_]", "src.*", "src[0]*2+1"}) {
      SCOPED_TRACE(reference + " FROM " + from);
      EXPECT_EQ(planStatus("SELECT " + reference + " STREAM y FROM " + from),
                noBlock(reference == "src[0]*2+1" ? "src[0]" : reference, "src"));
    }
    for (const std::string reference : {"aux[0]", "aux.u", "aux[_]", "aux.*"}) {
      SCOPED_TRACE(reference + " FROM " + from);
      EXPECT_EQ(planStatus("SELECT " + reference + " STREAM y FROM " + from), noBlock(reference, "aux"));
    }
  }
  // Strumien dodany do siebie: pola pierwszego wystapienia sa zmieszane z polami drugiego.
  for (const std::string from : {"SUMC(src+src)", "(src+src)@(1,4)", "SUMC((src>1)+src)"}) {
    SCOPED_TRACE(from);
    EXPECT_EQ(planStatus("SELECT src[0] STREAM y FROM " + from), noBlock("src[0]", "src"));
  }
}

// Kontrole zakresu mial tylko zapis `X[k]`; ten sam slot nazwany polem konczyl proces takze nad jednym strumieniem.
TEST(xcompiler, slot_outside_the_from_record_is_refused_in_every_notation) {
  // covers: compiler.compiler.32~1
  const auto outOfRange = [](const std::string &reference, const std::string &stream, int width) {
    return "Stream 'y': stream '" + stream + "' has " + std::to_string(width) + " element(s) in its FROM clause, so '" +
           reference + "' is out of range";
  };
  const std::vector<std::tuple<std::string, std::string, std::string, int>> cases{
      {"src[1]", "SUMC(src)", "src", 1},      {"src.w", "SUMC(src)", "src", 1},
      {"w", "SUMC(src)", "src", 1},           {"src.w", "src@(1,1)", "src", 1},
      {"w", "src@(1,1)", "src", 1},           {"src.w", "SUMC(src)+aux", "src", 1},  // czytalo `aux`
      {"t[2]", "SUMC(mix)", "mix", 1},        {"t[2]", "mix@(1,2)", "mix", 2},
      {"mix.z", "(mix@(1,1))+src", "mix", 1}, {"aux_2", "SUMC(src+aux)", "STREAM_ADD_src_aux", 1},
  };
  for (const auto &[reference, from, stream, width] : cases) {
    SCOPED_TRACE(reference + " FROM " + from);
    EXPECT_EQ(planStatus(kArraySource + "SELECT " + reference + " STREAM y FROM " + from), outOfRange(reference, stream, width));
  }
  EXPECT_EQ(planStatus("SELECT src[0], y.y_1 STREAM y FROM SUMC(src)"),
            "Stream 'y': the FROM record of 'y' has 1 element(s), so 'y.y_1' is out of range");
}

TEST(xcompiler, references_to_an_unmixed_block_keep_their_slots) {
  // covers: compiler.compiler.32~1
  using slots = std::vector<int>;
  const std::vector<std::tuple<std::string, std::string, slots>> cases{
      {"src[2]", "src@(1,3)", {2}},
      {"src[_]", "src@(1,3)", {0, 1, 2}},
      {"src.w", "src@(1,3)", {1}},
      {"w", "src@(1,3)", {1}},
      {"src[0]", "SUMC(src)", {0}},
      {"src.v", "SUMC(src)", {0}},
      {"src[_]", "SUMC(src@(1,5))", {0}},
      {"src[_]*aux[_]", "(src@(1,5))+aux", {0}},
      {"src[4], aux[0]", "(src@(1,5))+aux", {4, 5}},
      {"src[0], aux[0]", "(src+aux)>1", {0, 2}},
      {"src.w, aux.u", "((src+aux)>1)>2", {1, 2}},
      {"src[0], aux[0]", "SUMC(src)+(aux@(1,3))", {0, 1}},
      {"t[2], mix.z", "mix>1", {2, 3}},
      // Skladnik stojacy wprost w FROM ma pierwszenstwo przed zmieszanym.
      {"aux[_]", "SUMC(src+aux)+aux", {1}},
      {"src[_]", "((src+aux)@(1,3))+src", {3, 4}},
      // Nazwa strumienia posredniego i nazwa wlasna zapytania znacza caly rekord.
      {"STREAM_ADD_src_aux[1]", "(src+aux)@(1,2)", {1}},
      {"y[2]", "(src+aux)@(1,3)", {2}},
      {"*", "(src+aux)@(1,3)", {0, 1, 2}},
      {"*", "SUMC(src+aux)", {0}},
  };
  for (const auto &[list, from, expected] : cases) {
    SCOPED_TRACE(list + " FROM " + from);
    qTree plan;
    ASSERT_EQ(compilePlan(plan, kArraySource + "SELECT " + list + " STREAM y FROM " + from), "OK");
    EXPECT_EQ(slotsOf(plan, "y"), expected);
  }
}

// Skladowa przeplotu ma wlasna odmowe takze wtedy, gdy nad przeplotem stoi okno albo reduktor.
TEST(xcompiler, interleave_refusal_precedes_the_refusal_of_mixed_fields) {
  // covers: compiler.compiler.23~1, compiler.compiler.32~1
  for (const std::string from :
       {"(src#src2)@(1,2)", "(src#src2)@(1,4)", "SUMC(src#src2)", "((src#src2)+aux)@(1,3)", "SUMC((src+aux)#(src2+aux))"})
    for (const std::string reference : {"src[0]", "src.v", "src.*"}) {
      SCOPED_TRACE(reference + " FROM " + from);
      const std::string status = planStatus("SELECT " + reference + " STREAM y FROM " + from);
      EXPECT_TRUE(status.starts_with("Stream 'y' refers to 'src', which is a constituent of an interleave (#).")) << status;
    }
}

// Zapytanie ad hoc czyta ze strumienia posredniego, ktory juz dziala, takze gdy deduplikacja przepisala jego program.
TEST(xcompiler, mixed_fields_are_refused_next_to_a_running_plan) {
  // covers: compiler.compiler.32~1
  for (const std::string running : {"SELECT * STREAM k FROM src", "SELECT * STREAM k FROM SUMC(src+aux)",
                                    "SELECT * STREAM m FROM src+aux\nSELECT * STREAM k FROM ((src+aux)>1)@(1,3)"}) {
    SCOPED_TRACE(running);
    qTree live;
    ASSERT_EQ(compilePlan(live, running), "OK");
    const auto before = programsOf(live);
    compiler liveCompiler(live);
    for (const std::string from : {"SUMC(src+aux)", "((src+aux)>1)@(1,3)"}) {
      SCOPED_TRACE(from);
      for (const std::string reference : {"aux[0]", "aux.u"})
        EXPECT_EQ(attachTo(live, liveCompiler, "SELECT " + reference + " STREAM y FROM " + from).status,
                  noBlock(reference, "aux"));
    }
    EXPECT_EQ(programsOf(live), before);
    EXPECT_EQ(attachTo(live, liveCompiler, "SELECT y[0] STREAM y FROM SUMC(src+aux)").status, "OK");
  }
}

// ---- #765: odmowa odwolania do strumienia spoza FROM nie zalezy od pozostalych zapytan ----

namespace {
std::string outsideFrom(const std::string &query, const std::string &stream) {
  return "Stream '" + query + "' refers to '" + stream +
         "', which is not in its FROM clause. A field list reads only the streams named in FROM: refer to the field by its "
         "position in the record of a stream in FROM, or move the reference to a query whose FROM names '" +
         stream + "'.";
}
}  // namespace

// Rowne listy pol trafiaja do wspolnego strumienia razem z pomylka. Do #765 konczylo sie to bledem wewnetrznym kompilatora.
TEST(xcompiler, reference_outside_from_repeated_in_two_queries_is_refused) {
  // covers: compiler.compiler.33~1
  for (const std::string list : {"m[0]", "m[1]*2+1", "src[0], m[1]", "src2[0]", "src2.x"})
    for (const std::string from : {"src+aux", "aux+src", "(src>2)+aux"}) {
      SCOPED_TRACE(list + " FROM " + from);
      const std::string stream = list.starts_with("src2") ? "src2" : "m";
      const std::string y      = kCopyOfShift + "SELECT " + list + " STREAM y FROM src+aux\n";
      EXPECT_EQ(planStatus(y), outsideFrom("y", stream));
      EXPECT_EQ(planStatus(y + "SELECT " + list + " STREAM z FROM " + from), outsideFrom("y", stream));
    }
}

// `(src+aux)+src` i `(aux+src)+src` licza to samo, ale kazde ma w FROM inny strumien posredni. Do #765 wspolny strumien
// czytal nazwe za pierwsze zapytanie, wiec pomylka w drugim przechodzila przy wlaczonych przelacznikach.
TEST(xcompiler, reference_outside_from_is_not_excused_by_an_equivalent_query) {
  // covers: compiler.compiler.33~1
  const std::string y = "SELECT STREAM_ADD_src_aux[0] STREAM y FROM (src+aux)+src\n";
  EXPECT_EQ(planStatus(y + "SELECT STREAM_ADD_src_aux[0] STREAM z FROM (src+aux)+src"), "OK");
  EXPECT_EQ(planStatus(y + "SELECT STREAM_ADD_src_aux[0] STREAM z FROM (aux+src)+src"), outsideFrom("z", "STREAM_ADD_src_aux"));
}

// Deduplikacja zamienia `src>1` na `m`, a odmowa ma podac nazwe z zapytania.
TEST(xcompiler, refusal_outside_from_names_the_stream_the_user_wrote) {
  // covers: compiler.compiler.33~1
  EXPECT_EQ(planStatus(kCopyOfShift + "SELECT * STREAM q FROM (src>1)+aux\nSELECT STREAM_TIMEMOVE_1_src[0] STREAM y FROM src"),
            outsideFrom("y", "STREAM_TIMEMOVE_1_src"));
}

TEST(xcompiler, equal_references_inside_from_still_share_one_computation) {
  // covers: compiler.compiler.10~1, compiler.compiler.33~1
  qTree plan;
  ASSERT_EQ(compilePlan(plan, kCopyOfShift + "SELECT m[0] STREAM y FROM m+aux\nSELECT m[0] STREAM z FROM m+aux"), "OK");
#if RDB_OPT_SHARE_EQUIVALENT_SELECTS
  EXPECT_EQ(sourcesOf(plan, "y"), std::vector<std::string>{"STREAM_SELECT_y"});
  EXPECT_EQ(sourcesOf(plan, "z"), std::vector<std::string>{"STREAM_SELECT_y"});
#else
  const std::vector<std::string> own{"m", "aux"};
  EXPECT_EQ(sourcesOf(plan, "y"), own);
  EXPECT_EQ(sourcesOf(plan, "z"), own);
#endif
}

// ---- #760: regula na rodzinie generatora i na jednej jej instancji ----

namespace {
const std::string kChannels = "DECLARE w INTEGER[2] STREAM w, 1/20 TEXTFILE 'w.txt'\n";
const std::string kFamily   = kChannels + "SELECT w[$] STREAM ch[2] FROM w\n";
const std::string kByHand   = kChannels + "SELECT w[0] STREAM ch$0 FROM w\nSELECT w[1] STREAM ch$1 FROM w\n";

/// Status calego planu z pliku: odmowa parsera albo kompilatora.
std::string fileStatus(const std::string &rql) {
  qTree plan;
  testing::internal::CaptureStderr();
  std::string status = parsePlanText(plan, rql).status;
  testing::internal::GetCapturedStderr();
  return status == "OK" ? compiler(plan).compile() : status;
}
}  // namespace

// Regula rodziny ma dac dokladnie ten plan, ktory daja reguly wypisane recznie dla kazdego kanalu.
TEST(xcompiler, rule_on_a_generator_family_equals_rules_written_by_hand) {
  // covers: compiler.compiler.35~1, rqlparser.parser-rql-string.23~1
  // {warunek w regule rodziny, warunek dla ch$0, warunek dla ch$1}
  const std::vector<std::array<std::string, 3>> conditions{
      {"ch[0] > 5", "ch$0[0] > 5", "ch$1[0] > 5"},
      {"ch.ch_0 > 5", "ch$0.ch$0_0 > 5", "ch$1.ch$1_0 > 5"},
      {"ch[?K]*2 > 5 AND NOT ch.ch_0 = 7", "ch$0[?K]*2 > 5 AND NOT ch$0.ch$0_0 = 7", "ch$1[?K]*2 > 5 AND NOT ch$1.ch$1_0 = 7"},
      {"Abs(-ch[0]) > 5", "Abs(-ch$0[0]) > 5", "Abs(-ch$1[0]) > 5"},
      {"1 = 1", "1 = 1", "1 = 1"},
  };
  for (const auto &[family, first, second] : conditions)
    for (const std::string action : {"DO DUMP 0 TO 1", "DO DUMP -2 TO 3 RETENTION 4", "DO SYSTEM 'true'"}) {
      SCOPED_TRACE(family + " " + action);
      const std::string constant  = "LET K = 0\n";
      const std::string generated = letPlanFingerprint(constant + kFamily + "RULE high ON ch WHEN " + family + " " + action);
      EXPECT_EQ(generated, letPlanFingerprint(constant + kByHand + "RULE high ON ch$0 WHEN " + first + " " + action +
                                              "\nRULE high ON ch$1 WHEN " + second + " " + action));
      EXPECT_TRUE(generated.contains("|rule:high")) << generated;
    }

  // Pola z `SELECT *` maja nazwy zrodel, wiec w regule zmienia sie tylko nazwa strumienia - takze gdy nazwa zrodla zaczyna
  // sie od nazwy rodziny (`z_in`).
  for (const std::string source : {"w", "z_in"}) {
    SCOPED_TRACE(source);
    const std::string input = "SELECT w[1] STREAM z_in FROM w\n";
    const std::string tail  = "." + source + "_0 > 5 DO DUMP 0 TO 1\n";
    const std::string star =
        letPlanFingerprint(kFamily + input + "SELECT * STREAM z[2] FROM " + source + "+ch[$]\nRULE high ON z WHEN z" + tail);
    EXPECT_EQ(star,
              letPlanFingerprint(kByHand + input + "SELECT * STREAM z$0 FROM " + source + "+ch$0\nSELECT * STREAM z$1 FROM " +
                                 source + "+ch$1\nRULE high ON z$0 WHEN z$0" + tail + "RULE high ON z$1 WHEN z$1" + tail));
    EXPECT_TRUE(star.contains("|rule:high")) << star;
  }
}

TEST(xcompiler, rule_on_one_instance_lands_only_on_that_instance) {
  // covers: compiler.compiler.35~1, rqlparser.parser-rql-string.23~1
  const std::string high = "RULE high ON ch$1 WHEN ch$1[0] > 5 AND ch$1.ch$1_0 < 9 DO DUMP 0 TO 1\n";
  EXPECT_EQ(letPlanFingerprint(kFamily + high), letPlanFingerprint(kByHand + high));

  // Osobna zmienna na kanal. Numer w tekscie rozstrzyga konflikt zapisu (D3), wiec ma byc ten sam co w zapisie recznym.
  const std::string sums = "VAR A = 0\nVAR B = 0\nRULE s ON ch$1 WHEN 1 = 1 DO SET ?B = ?B + ch$1[0]\n" + high +
                           "RULE s ON ch$0 WHEN 1 = 1 DO SET ?A = ?A + ch$0[0]\n";
  const auto rulesOf = [](const std::string &rql) {
    qTree plan;
    EXPECT_EQ(parsePlanText(plan, rql).status, "OK");
    EXPECT_EQ(compiler(plan).compile(), "OK");
    std::vector<std::string> rules;
    for (const auto &q : plan)
      for (const auto &r : q.lRules) {
        std::ostringstream os;
        os << q.id << "/" << r.name << "/" << r.textOrder << "/" << r.setTarget;
        for (const auto &t : r.setValue)
          os << "/" << t;
        EXPECT_FALSE(r.generatorInstance.has_value()) << os.str();
        rules.push_back(os.str());
      }
    return rules;
  };
  EXPECT_EQ(rulesOf(kFamily + sums).size(), 3U);
  EXPECT_EQ(rulesOf(kFamily + sums), rulesOf(kByHand + sums));
}

TEST(xcompiler, rule_that_does_not_fit_the_generator_family_is_refused) {
  // covers: compiler.compiler.25~1, compiler.compiler.35~1, rqlparser.parser-rql-string.23~1
  const std::string dump = " DO DUMP 0 TO 1";
  const auto noStream    = [](const std::string &name) {
    return "Rule 'r' refers to stream '" + name + "', but no such stream is defined";
  };
  const auto foreign = [](const std::string &attached, const std::string &other) {
    return "Stream '" + attached + "': rule 'r' refers to stream '" + other +
           "', but a rule condition reads only the record of the stream it is attached to. Refer to it by its own name, for "
           "example '" +
           attached + "[0]'.";
  };
  const std::string familyInList = "refers to 'ch[0]', but 'ch' is a stream generator family, not a stream.";
  const std::vector<std::pair<std::string, std::string>> cases{
      {"RULE r ON ch$2 WHEN 1 = 1" + dump, noStream("ch$2")},
      {"RULE r ON ch$7 WHEN ch$7[0] > 5" + dump, noStream("ch$7")},
      {"RULE r ON ch$01 WHEN 1 = 1" + dump, noStream("ch$01")},
      {"RULE r ON ch$ WHEN 1 = 1" + dump, noStream("ch$")},
      {"RULE r ON ch$99999999999 WHEN 1 = 1" + dump, noStream("ch$99999999999")},
      // Cudzy rekord: inna instancja w regule rodziny i w regule instancji.
      {"RULE r ON ch WHEN ch$0[0] > 5" + dump, foreign("ch$1", "ch$0")},
      {"RULE r ON ch$1 WHEN ch$0[0] > 5" + dump, foreign("ch$1", "ch$0")},
      // Nazwa rodziny poza regula tej rodziny (#758).
      {"RULE r ON ch$1 WHEN ch[0] > 5" + dump, familyInList},
      {"SELECT ch[0] STREAM y FROM w", familyInList},
      {"SELECT w[0] STREAM y FROM w\nRULE r ON y WHEN ch[0] > 5" + dump, familyInList},
      {"SELECT w[0] STREAM y FROM w\nRULE r ON y WHEN ch.ch_0 > 5" + dump, "'ch' is a stream generator family, not a stream."},
      {"RULE r ON ch WHEN ch[1] > 5" + dump, "reads the record of 'ch$0', which has 1 element(s), so 'ch$0[1]' is out of range"},
      {"RULE r ON ch WHEN ch.nosuch > 5" + dump, "stream 'ch$0' has no field 'nosuch'"},
      // Numer instancji w regule zostaje odmowa.
      {"RULE r ON ch WHEN ch[0] > $" + dump, "rule 'r' uses '$'"},
      {"RULE r ON ch WHEN ch[$] > 5" + dump, "malformed field reference 'ch[$]'"},
      {"VAR V = 0\nRULE r ON ch WHEN 1 = 1 DO SET ?V = ch[0]", "Rule 'r' on stream generator 'ch' uses DO SET"},
      // Ta sama nazwa reguly dwa razy na jednej instancji.
      {"RULE r ON ch WHEN 1 = 1" + dump + "\nRULE r ON ch$1 WHEN 1 = 1" + dump, "Rule 'r' is already defined on stream 'ch$1'"},
      {"RULE r ON ch$1 WHEN 1 = 1" + dump + "\nRULE r ON ch WHEN 1 = 1" + dump, "Rule 'r' is already defined on stream 'ch$1'"},
      {"RULE r ON ch$1 WHEN 1 = 1" + dump + "\nRULE r ON ch$1 WHEN 1 = 1" + dump,
       "Rule 'r' is already defined on stream 'ch$1'"},
      {"RULE r ON ch WHEN 1 = 1" + dump + "\nRULE r ON ch WHEN 1 = 1" + dump, "Rule 'r' is already defined on stream 'ch'"},
  };
  for (const auto &[rql, refusal] : cases) {
    SCOPED_TRACE(rql);
    const std::string status = fileStatus(kFamily + rql);
    EXPECT_TRUE(status.contains(refusal)) << status;
  }
  EXPECT_EQ(fileStatus(kFamily + "RULE r ON ch$0 WHEN 1 = 1" + dump + "\nRULE r ON ch$1 WHEN 1 = 1" + dump), "OK");
}

// Nazwa z ON znaczy to samo co w FROM: strumien, takze instancja, wygrywa z rodzina o tej samej nazwie. Do 0.1.18
// rozstrzygala kolejnosc w tekscie.
TEST(xcompiler, rule_prefers_a_stream_over_a_generator_family_of_the_same_name) {
  // covers: rqlparser.parser-rql-string.23~1
  const auto attachedTo = [](const std::string &queries, const std::string &rule) {
    qTree plan;
    EXPECT_EQ(compilePlan(plan, queries + rule), "OK");
    std::set<std::string> streams;
    for (const auto &q : plan)
      if (!q.lRules.empty()) streams.insert(q.id);
    return streams;
  };
  const std::string family = "SELECT src[$] STREAM ch[2] FROM src\n";
  const std::string stream = "SELECT src[0], src[1] STREAM ch FROM src\n";
  for (const std::string condition : {"ch[1] > 5", "ch.ch_1 > 5", "1 = 1"}) {
    SCOPED_TRACE(condition);
    const std::string rule = "RULE r ON ch WHEN " + condition + " DO DUMP 0 TO 1";
    EXPECT_EQ(attachedTo(family + stream, rule), std::set<std::string>{"ch"});
    EXPECT_EQ(attachedTo(stream + family, rule), std::set<std::string>{"ch"});
  }
  const std::string outer = "SELECT src[$] STREAM a[2] FROM src\n";
  const std::string inner = "SELECT src[$] STREAM a$1[2] FROM src\n";
  for (const std::string &queries : {outer + inner, inner + outer}) {
    SCOPED_TRACE(queries);
    EXPECT_EQ(attachedTo(queries, "RULE r ON a$1 WHEN a$1[0] > 5 DO DUMP 0 TO 1"), std::set<std::string>{"a$1"});
    EXPECT_EQ(attachedTo(queries, "RULE r ON a$1$0 WHEN a$1$0[0] > 5 DO DUMP 0 TO 1"), std::set<std::string>{"a$1$0"});
  }
}

// Instancja pisze plik `ch$1_<regula>`, a nazwe `ch$1_a` moze nosic zwykly strumien. Do 0.1.18 taki plan byl przyjmowany.
TEST(xparser, dump_file_shared_with_a_generator_instance_is_refused) {
  // covers: rqlparser.parser-rql-string.23~1
  const auto refusal = [](const std::string &rule, const std::string &on, const std::string &other, const std::string &at) {
    return "Rule '" + rule + "' on stream '" + on + "' would write the same dump file as rule '" + other + "' on stream '" + at +
           "' (" + on + "_" + rule + "_dump*.tmp); rename the rule or the stream";
  };
  const std::string plan = kFamily + "SELECT w[0] STREAM ch$1_a FROM w\n";
  const std::string b    = "RULE b ON ch$1_a WHEN 1 = 1 DO DUMP 0 TO 1\n";
  for (const std::string on : {"ch", "ch$1"}) {
    SCOPED_TRACE(on);
    const std::string ab = "RULE a_b ON " + on + " WHEN 1 = 1 DO DUMP 0 TO 1\n";
    EXPECT_EQ(fileStatus(plan + ab + b), refusal("b", "ch$1_a", "a_b", "ch$1"));
    EXPECT_EQ(fileStatus(plan + b + ab), refusal("a_b", "ch$1", "b", "ch$1_a"));
  }
  EXPECT_EQ(fileStatus(kFamily + "RULE r ON ch WHEN 1 = 1 DO DUMP 0 TO 1\nRULE R ON ch$1 WHEN 1 = 1 DO DUMP 0 TO 1"),
            refusal("R", "ch$1", "r", "ch$1"));
  EXPECT_EQ(fileStatus(plan + "RULE a_b ON ch$0 WHEN 1 = 1 DO DUMP 0 TO 1\n" + b), "OK");
  EXPECT_EQ(fileStatus(plan + "RULE a_b ON ch WHEN 1 = 1 DO SYSTEM 'true'\n" + b), "OK");
}

// ---- #761: zapytanie ad hoc wskazuje instancje dzialajacej rodziny przez FROM ch[k] ----

namespace {
/// Dzialajacy plan po dolaczeniu `statement`, wypisany zapytanie po zapytaniu, i nazwy dodanych strumieni. Po odmowie
/// zostaje sam jej tekst.
std::string runningPlanWith(const std::string &running, const std::vector<std::string> &statements) {
  qTree live;
  if (const std::string parsed = parsePlanText(live, running).status; parsed != "OK") return "parse: " + parsed;
  compiler liveCompiler(live);
  if (const std::string compiled = liveCompiler.compile(); compiled != "OK") return "compile: " + compiled;
  std::ostringstream os;
  for (const auto &statement : statements) {
    const auto outcome = attachTo(live, liveCompiler, statement);
    if (outcome.status != "OK") return outcome.status;
    for (const auto &name : outcome.added)
      os << "added " << name << "\n";
  }
  for (auto &q : live)
    os << q << "|lat:" << q.startupLatency << "|origin:" << q.logicalOrigin << "\n";
  return os.str();
}
}  // namespace

// `ch[1]` i `ch$1` to ten sam strumien, wiec dzialajacy plan ma wyjsc ten sam co do programu, pola i ogona.
TEST(xcompiler, attached_query_reads_a_running_generator_instance_by_index) {
  // covers: compiler.compiler.36~1
  const std::string shifted  = "SELECT * STREAM m FROM (ch[1]>1)+w\n";
  const std::string sameName = "SELECT * STREAM ch FROM w\n";
  struct attachment {
    std::string running;
    std::string byIndex;
    std::string byName;
  };
  const std::vector<attachment> cases{
      {kFamily, "SELECT * STREAM a FROM ch[1]", "SELECT * STREAM a FROM ch$1"},
      {kFamily, "SELECT * STREAM a FROM ch[0+1]", "SELECT * STREAM a FROM ch$1"},
      {kFamily, "SELECT * STREAM a FROM ch [ (2 - 1) * 1 ]", "SELECT * STREAM a FROM ch$1"},
      {kFamily, "SELECT ch$1[0], w[0] STREAM a FROM ch[1]+w", "SELECT ch$1[0], w[0] STREAM a FROM ch$1+w"},
      {kFamily, "SELECT * STREAM a FROM ch[0]#ch[1]", "SELECT * STREAM a FROM ch$0#ch$1"},
      {kByHand, "SELECT * STREAM a FROM ch[1]", "SELECT * STREAM a FROM ch$1"},
      // Podwyrazenie dzialajacego strumienia posredniego jest rozpoznawane w obu zapisach (#748).
      {kFamily + shifted, "SELECT * STREAM a FROM (ch[1]>1)+w", "SELECT * STREAM a FROM (ch$1>1)+w"},
      // Zwykly strumien o nazwie rodziny niczego nie zaslania, tak jak w planie z pliku.
      {kFamily + sameName, "SELECT * STREAM a FROM ch[1]", "SELECT * STREAM a FROM ch$1"},
  };
  for (const auto &[running, byIndex, byName] : cases) {
    SCOPED_TRACE(running + "<- " + byIndex);
    const std::string plan = runningPlanWith(running, {byIndex});
    EXPECT_EQ(plan, runningPlanWith(running, {byName}));
    EXPECT_TRUE(plan.starts_with("added a\n")) << plan;
  }
}

// Zapytanie ad hoc samo moze byc rodzina, a rodzina dolaczona wczesniej dziala tak jak rodzina planu startowego.
TEST(xcompiler, attached_generator_reads_and_becomes_a_running_family) {
  // covers: compiler.compiler.36~1
  qTree live;
  ASSERT_EQ(parsePlanText(live, kFamily).status, "OK");
  compiler liveCompiler(live);
  ASSERT_EQ(liveCompiler.compile(), "OK");
  ASSERT_EQ(attachTo(live, liveCompiler, "SELECT * STREAM d[2] FROM w+ch[1-$]").status, "OK");
  EXPECT_EQ(sourcesOf(live, "d$0"), (std::vector<std::string>{"w", "ch$1"}));
  EXPECT_EQ(sourcesOf(live, "d$1"), (std::vector<std::string>{"w", "ch$0"}));
  ASSERT_EQ(attachTo(live, liveCompiler, "SELECT * STREAM e FROM d[1]").status, "OK");
  EXPECT_EQ(sourcesOf(live, "e"), (std::vector<std::string>{"d$1"}));
}

TEST(xcompiler, attached_query_outside_the_running_family_is_refused) {
  // covers: compiler.compiler.36~1
  const std::string notFamily = "but 'w' is not a stream generator";
  const std::vector<std::pair<std::string, std::string>> cases{
      {"SELECT * STREAM a FROM ch[7]", "Stream 'a' references 'ch[7]' outside the range 0..1"},
      {"SELECT * STREAM a FROM ch[2]", "Stream 'a' references 'ch[2]' outside the range 0..1"},
      {"SELECT * STREAM a FROM ch[0-1]", "Stream 'a' references 'ch[0-1]' outside the range 0..1"},
      {"SELECT * STREAM a FROM ch[4294967297]", "Stream 'a' references 'ch[4294967297]' outside the range 0..1"},
      {"SELECT * STREAM d[3] FROM ch[$]", "Stream 'd$2' references 'ch[2]' outside the range 0..1"},
      {"SELECT * STREAM a FROM ch[$]", "Stream 'a' uses '$' in 'ch[$]' outside a stream generator"},
      {"SELECT * STREAM a FROM w[1]", "Stream 'a' references 'w[1]' " + notFamily},
      {"SELECT * STREAM a FROM w[0]", "Stream 'a' references 'w[0]' " + notFamily},
  };
  for (const auto &[statement, refusal] : cases) {
    SCOPED_TRACE(statement);
    EXPECT_EQ(runningPlanWith(kFamily, {statement}), refusal);
  }
  // W planie z pliku rodzina musi stac w tekscie: strumien nazwany recznie `ch$1` nia nie jest.
  EXPECT_EQ(fileStatus(kByHand + "SELECT * STREAM a FROM ch[1]\n"),
            "Stream 'a' references 'ch[1]' but 'ch' is not a stream generator");
}
