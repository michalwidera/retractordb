// Tabelaryczna regresja pojemności źródeł deklarowanych dla różnicy i sumy
// strumieni. Uzupełnia scenariusz integracyjny k24_capacity o ułamkowe fazy
// i różne szerokości rekordu. Oczekiwania pochodzą z niezależnego przeglądu
// jednego okresu fazowego, bez wywoływania funkcji silnika liczących ogon
// ani computeRequiredCapacities().

#include <algorithm>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <boost/rational.hpp>

#include "retractor/lib/compiler.hpp"
#include "retractor/lib/qTree.hpp"
#include "retractor/lib/RQLParser.hpp"

namespace {

using ratio = boost::rational<int>;

int floorOf(const ratio &value) {
  const int numerator   = value.numerator();
  const int denominator = value.denominator();
  const int quotient    = numerator / denominator;
  return numerator < 0 && numerator % denominator != 0 ? quotient - 1 : quotient;
}

int ceilOf(const ratio &value) { return -floorOf(-value); }

std::string ratioText(const ratio &value) {
  return std::to_string(value.numerator()) + "/" + std::to_string(value.denominator());
}

std::string declareSource(const std::string &id, int width, const ratio &delta) {
  std::string rql = "DECLARE ";
  for (int field = 0; field < width; ++field)
    rql += (field == 0 ? "" : ", ") + std::string("f") + std::to_string(field) + " INTEGER";
  return rql + " STREAM " + id + ", " + ratioText(delta) + " FILE '" + id + ".txt'\n";
}

constexpr int kDeclarationPrefetch = 2;

// W chwili emisji rekordu n konsumenta źródło ma na czole
// floor((n+1+Wout)*ratio) - Wsrc rekordów z modelu czasu. Potrzebny jest rekord
// ceil(n*ratio), a deklaracja ma jeszcze dwa rekordy prefetchu realizacyjnego.
// Reszty n*ratio powtarzają się po mianowniku zredukowanego ilorazu.
int eventCapacity(const ratio &intervalRatio, int outputTail, int sourceTail, int prefetch) {
  int required = 1;
  for (int n = 0; n < intervalRatio.denominator(); ++n) {
    const int sourceCount = floorOf(ratio(n + 1 + outputTail) * intervalRatio) - sourceTail;
    const int sourceIndex = ceilOf(ratio(n) * intervalRatio);
    required              = std::max(required, sourceCount - sourceIndex + prefetch);
  }
  return required;
}

struct subtractCapacityCase {
  ratio intervalRatio;
  int sourceWidth;
  int expectedTail;
  int expectedCapacity;
};

// K24/H10 (2026-08-18): ogon spadl z 1 na 0 we wszystkich siedmiu przypadkach, bo
// znikla galaz deklaracyjna w SubtractStartupLatency() - dokladala slot ZAWSZE, choc
// deklaracja ma ogon zerowy. Wartosci ogona pochodza z modelu zdarzeniowego kampanii
// K24 (2669/2669 i 2670/2670 wezlow `-` o skladowej deklarowanej na obu ziarnach),
// pojemnosci z eventCapacity() ponizej - czyli z niezaleznego przegladu okresu, ktory
// test i tak sprawdza osobnym EXPECT_EQ. Pojemnosc jest funkcja ogona, wiec zawyzony
// ogon zawyzal tez wymagana historie.
const std::vector<subtractCapacityCase> subtractCases{
    {.intervalRatio = ratio(1), .sourceWidth = 1, .expectedTail = 0, .expectedCapacity = 3},
    {.intervalRatio = ratio(3, 2), .sourceWidth = 2, .expectedTail = 0, .expectedCapacity = 3},
    {.intervalRatio = ratio(2), .sourceWidth = 3, .expectedTail = 0, .expectedCapacity = 4},
    {.intervalRatio = ratio(7, 3), .sourceWidth = 4, .expectedTail = 0, .expectedCapacity = 4},
    {.intervalRatio = ratio(3), .sourceWidth = 1, .expectedTail = 0, .expectedCapacity = 5},
    {.intervalRatio = ratio(4), .sourceWidth = 2, .expectedTail = 0, .expectedCapacity = 6},
    {.intervalRatio = ratio(5), .sourceWidth = 4, .expectedTail = 0, .expectedCapacity = 7},
};

// ADD wybiera rekord floor(n*Dout/Dsrc) każdej składowej. Ogon jest najmniejszą
// liczbą slotów wyjścia, dla której chwila emisji nie poprzedza dostępności tego
// rekordu. Przegląd mianownika ilorazu obejmuje wszystkie fazy Beatty'ego.
int addSourceTail(const ratio &outputToSourceRatio) {
  int required = 0;
  for (int n = 0; n < outputToSourceRatio.denominator(); ++n) {
    const int sourceIndex = floorOf(ratio(n) * outputToSourceRatio);
    const ratio deficit   = ratio(sourceIndex + 1) / outputToSourceRatio - ratio(n + 1);
    required              = std::max(required, ceilOf(deficit));
  }
  return required;
}

int addEventCapacity(const ratio &outputToSourceRatio, int outputTail) {
  constexpr int declarationPrefetch = 2;
  int required                      = 1;
  for (int n = 0; n < outputToSourceRatio.denominator(); ++n) {
    const int sourceCount = floorOf(ratio(n + 1 + outputTail) * outputToSourceRatio);
    const int sourceIndex = floorOf(ratio(n) * outputToSourceRatio);
    required              = std::max(required, sourceCount - sourceIndex + declarationPrefetch);
  }
  return required;
}

struct addCapacityCase {
  ratio leftDelta;
  ratio rightDelta;
  int leftWidth;
  int rightWidth;
  int expectedTail;
  int expectedLeftCapacity;
  int expectedRightCapacity;
};

const std::vector<addCapacityCase> addCases{
    {.leftDelta             = ratio(1, 100),
     .rightDelta            = ratio(1, 100),
     .leftWidth             = 1,
     .rightWidth            = 2,
     .expectedTail          = 0,
     .expectedLeftCapacity  = 3,
     .expectedRightCapacity = 3},
    {.leftDelta             = ratio(1, 100),
     .rightDelta            = ratio(3, 200),
     .leftWidth             = 2,
     .rightWidth            = 3,
     .expectedTail          = 1,
     .expectedLeftCapacity  = 4,
     .expectedRightCapacity = 4},
    {.leftDelta             = ratio(1, 100),
     .rightDelta            = ratio(3, 100),
     .leftWidth             = 3,
     .rightWidth            = 1,
     .expectedTail          = 2,
     .expectedLeftCapacity  = 5,
     .expectedRightCapacity = 3},
    {.leftDelta             = ratio(1, 50),
     .rightDelta            = ratio(3, 100),
     .leftWidth             = 4,
     .rightWidth            = 2,
     .expectedTail          = 1,
     .expectedLeftCapacity  = 4,
     .expectedRightCapacity = 4},
    {.leftDelta             = ratio(3, 100),
     .rightDelta            = ratio(1, 100),
     .leftWidth             = 1,
     .rightWidth            = 4,
     .expectedTail          = 2,
     .expectedLeftCapacity  = 3,
     .expectedRightCapacity = 5},
};

}  // namespace

TEST(capacities, subtract_declared_matches_event_table) {
  // covers: soperations.subtract-startup-latency.1~1, compiler.compiler.8~1
  const ratio sourceDelta(1, 100);

  for (const auto &testCase : subtractCases) {
    const ratio targetDelta = sourceDelta * testCase.intervalRatio;
    const std::string rql   = declareSource("src", testCase.sourceWidth, sourceDelta) + "SELECT * STREAM result FROM src-" +
                            ratioText(targetDelta) + "\n";

    qTree instance;
    auto [parseResult, keyword, name] = parserRQLString(instance, rql);
    ASSERT_EQ(parseResult, "OK") << rql;

    compiler compilerInstance(instance);
    ASSERT_EQ(compilerInstance.compile(), "OK") << rql;

    const auto &result = instance.getQuery("result");
    EXPECT_EQ(result.rInterval, targetDelta) << rql;
    EXPECT_EQ(result.startupLatency, testCase.expectedTail) << rql;
    EXPECT_EQ(eventCapacity(testCase.intervalRatio, testCase.expectedTail, 0, kDeclarationPrefetch), testCase.expectedCapacity)
        << rql;
    EXPECT_EQ(instance.maxCapacity.at("src"), testCase.expectedCapacity) << rql;
  }
}

// Źródłem jest strumień, a nie deklaracja (#752): bez prefetchu, za to z własnym ogonem. Do 0.1.18 wychodziło
// tu ceil(Wout*ratio) - Wsrc, czyli przy zerowym ogonie zawsze 1, i `-` czytało rekord spoza pierścienia.
TEST(capacities, subtract_over_a_query_matches_event_table) {
  // covers: compiler.compiler.8~1
  struct queryCase {
    std::string from;
    ratio sourceDelta;
    int sourceTail;
    ratio intervalRatio;
    int expectedCapacity;
  };
  const std::vector<queryCase> cases{
      {.from = "src", .sourceDelta = ratio(1, 100), .sourceTail = 0, .intervalRatio = ratio(1), .expectedCapacity = 1},
      {.from = "src", .sourceDelta = ratio(1, 100), .sourceTail = 0, .intervalRatio = ratio(3, 2), .expectedCapacity = 1},
      {.from = "src", .sourceDelta = ratio(1, 100), .sourceTail = 0, .intervalRatio = ratio(2), .expectedCapacity = 2},
      {.from = "src", .sourceDelta = ratio(1, 100), .sourceTail = 0, .intervalRatio = ratio(20, 7), .expectedCapacity = 2},
      {.from = "src", .sourceDelta = ratio(1, 100), .sourceTail = 0, .intervalRatio = ratio(10), .expectedCapacity = 10},
      {.from = "src#src", .sourceDelta = ratio(1, 200), .sourceTail = 1, .intervalRatio = ratio(1), .expectedCapacity = 1},
      {.from = "src#src", .sourceDelta = ratio(1, 200), .sourceTail = 1, .intervalRatio = ratio(5, 2), .expectedCapacity = 1},
      {.from = "src#src", .sourceDelta = ratio(1, 200), .sourceTail = 1, .intervalRatio = ratio(4), .expectedCapacity = 3},
      {.from = "src#other", .sourceDelta = ratio(3, 500), .sourceTail = 2, .intervalRatio = ratio(10), .expectedCapacity = 8},
      {.from = "src+other", .sourceDelta = ratio(1, 100), .sourceTail = 1, .intervalRatio = ratio(7, 3), .expectedCapacity = 3},
  };
  for (const auto &testCase : cases) {
    const std::string rql = declareSource("src", 1, ratio(1, 100)) + declareSource("other", 1, ratio(3, 200)) +
                            "SELECT * STREAM mid FROM " + testCase.from + " VOLATILE\nSELECT * STREAM result FROM mid-" +
                            ratioText(testCase.sourceDelta * testCase.intervalRatio) + "\n";
    SCOPED_TRACE(rql);
    qTree plan;
    ASSERT_EQ(std::get<0>(parserRQLString(plan, rql)), "OK");
    ASSERT_EQ(compiler(plan).compile(), "OK");
    ASSERT_EQ(plan.getQuery("mid").rInterval, testCase.sourceDelta);
    EXPECT_EQ(plan.getQuery("mid").startupLatency, testCase.sourceTail);
    const int outputTail = plan.getQuery("result").startupLatency;
    EXPECT_EQ(eventCapacity(testCase.intervalRatio, outputTail, testCase.sourceTail, 0), testCase.expectedCapacity);
    EXPECT_EQ(plan.maxCapacity.at("mid"), testCase.expectedCapacity);
    EXPECT_EQ(plan.getQuery("mid").policy.second, static_cast<std::size_t>(testCase.expectedCapacity));
  }
}

// Ta sama liczba rozstrzyga o retencji na dysku: `mid-1/10` potrzebuje 10 rekordów, a po rotacji zostają 3.
TEST(capacities, subtract_over_too_short_disk_retention_is_refused) {
  // covers: compiler.compiler.8~1
  const auto compile = [](const std::string &retention) {
    qTree plan;
    EXPECT_EQ(
        std::get<0>(parserRQLString(plan, declareSource("src", 1, ratio(1, 100)) + "SELECT * STREAM mid FROM src RETENTION " +
                                              retention + "\nSELECT * STREAM result FROM mid-1/10\n")),
        "OK");
    return compiler(plan).compile();
  };
  EXPECT_EQ(compile("2 2"),
            "Stream 'mid' keeps only 3 record(s) on disk under RETENTION 2 2, but the plan reads 10 record(s) back from it");
  EXPECT_EQ(compile("9 2"), "OK");
}

TEST(capacities, add_declared_matches_event_table) {
  // covers: soperations.add-startup-latency.1~1, compiler.compiler.8~1
  for (const auto &testCase : addCases) {
    const ratio outputDelta = std::min(testCase.leftDelta, testCase.rightDelta);
    const ratio leftRatio   = outputDelta / testCase.leftDelta;
    const ratio rightRatio  = outputDelta / testCase.rightDelta;
    const std::string rql   = declareSource("left", testCase.leftWidth, testCase.leftDelta) +
                            declareSource("right", testCase.rightWidth, testCase.rightDelta) +
                            "SELECT * STREAM result FROM left+right\n";

    qTree instance;
    auto [parseResult, keyword, name] = parserRQLString(instance, rql);
    ASSERT_EQ(parseResult, "OK") << rql;

    compiler compilerInstance(instance);
    ASSERT_EQ(compilerInstance.compile(), "OK") << rql;

    const auto &result = instance.getQuery("result");
    EXPECT_EQ(result.rInterval, outputDelta) << rql;
    EXPECT_EQ(std::max(addSourceTail(leftRatio), addSourceTail(rightRatio)), testCase.expectedTail) << rql;
    EXPECT_EQ(result.startupLatency, testCase.expectedTail) << rql;
    EXPECT_EQ(addEventCapacity(leftRatio, testCase.expectedTail), testCase.expectedLeftCapacity) << rql;
    EXPECT_EQ(addEventCapacity(rightRatio, testCase.expectedTail), testCase.expectedRightCapacity) << rql;
    EXPECT_EQ(instance.maxCapacity.at("left"), testCase.expectedLeftCapacity) << rql;
    EXPECT_EQ(instance.maxCapacity.at("right"), testCase.expectedRightCapacity) << rql;
  }
}

// Ujemny zakres DUMP siega historii strumienia, NA KTORYM wisi regula: `dumpManager`
// czyta ja przez `getPayload(<strumien reguly>, k)`. Do 2026-09-05 kompilator podbijal
// pojemnosc ZRODLA z klauzuli FROM, wiec glebokosc dostawal ktos inny niz ten, kto z niej
// korzysta - a dla strumienia trzymanego w pamieci (MEMORY) znaczy to rekord, ktorego
// po prostu nie ma.
TEST(capacities, rule_history_depth_lands_on_the_rule_owner) {
  constexpr int historyDepth = 7;

  qTree instance;
  auto [parseResult, keyword, name] = parserRQLString(instance, R"(
        DECLARE a INTEGER STREAM src, 1 BINFILE 'src.dat'
        SELECT src[0] STREAM dst FROM src STORAGE MEMORY
        RULE r ON dst WHEN dst[0] > 0 DO DUMP -7 TO 1
      )");
  ASSERT_EQ(parseResult, "OK");

  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK");

  EXPECT_EQ(instance.maxCapacity.at("dst"), historyDepth + 1);
  EXPECT_EQ(instance.getQuery("dst").policy.second, historyDepth + 1);
  EXPECT_LT(instance.maxCapacity.at("src"), historyDepth);
}

// #419: H rekordow historii i rekord biezacy musza miescic sie jednoczesnie.
// Jawne RETENTION jest minimum pierscienia, nie ograniczeniem potrzeby planu.
TEST(capacities, dump_history_and_current_record_fit_in_memory) {
  for (const int historyDepth : {1, 3, 65536}) {
    for (const int retention : {0, historyDepth, historyDepth + 1, historyDepth + 3}) {
      SCOPED_TRACE("H=" + std::to_string(historyDepth) + ", RETENTION=" + std::to_string(retention));
      const auto retentionClause = retention == 0 ? "" : " RETENTION " + std::to_string(retention);
      qTree plan;
      ASSERT_EQ(std::get<0>(parserRQLString(plan,
                                            "DECLARE value INTEGER STREAM src, 1 BINFILE 'src.dat'\n"
                                            "SELECT src[0] STREAM result FROM src" +
                                                retentionClause +
                                                " STORAGE MEMORY\n"
                                                "RULE capture ON result WHEN result[0] = 10 DO DUMP -" +
                                                std::to_string(historyDepth) + " TO 1\n")),
                "OK");
      ASSERT_EQ(compiler(plan).compile(), "OK");
      EXPECT_EQ(plan.maxCapacity.at("result"), historyDepth + 1);
      EXPECT_EQ(plan.getQuery("result").policy.second, std::max(retention, historyDepth + 1));
    }
  }
}

TEST(capacities, dump_without_history_keeps_the_single_record_memory_ring) {
  for (const auto *range : {"0 TO 1", "2 TO 4"}) {
    qTree plan;
    ASSERT_EQ(std::get<0>(parserRQLString(plan, std::string("DECLARE value INTEGER STREAM src, 1 BINFILE 'src.dat'\n"
                                                            "SELECT src[0] STREAM result FROM src STORAGE MEMORY\n"
                                                            "RULE capture ON result WHEN result[0] = 10 DO DUMP ") +
                                                    range + "\n")),
              "OK");
    ASSERT_EQ(compiler(plan).compile(), "OK");
    EXPECT_EQ(plan.getQuery("result").policy.second, 1U) << range;
  }
}

// Tuz po rotacji zostaje (segments-1)*capacity+1 rekordow. Przy H=3 trzy
// rekordy sa za malo, cztery wystarczaja - takze dla retencji z konfiguracji.
TEST(capacities, disk_retention_covers_dump_history_and_current_record) {
  for (const auto *storage : {"DEFAULT", "DIRECT"}) {
    for (const bool fromConfig : {false, true}) {
      for (const int segments : {3, 4}) {
        SCOPED_TRACE(std::string(storage) + ", config=" + std::to_string(fromConfig) + ", segments=" + std::to_string(segments));
        const auto retentionClause = fromConfig ? "" : " RETENTION 1 " + std::to_string(segments);
        qTree plan;
        ASSERT_EQ(std::get<0>(parserRQLString(plan,
                                              "DECLARE value INTEGER STREAM src, 1 BINFILE 'src.dat'\n"
                                              "SELECT src[0] STREAM result FROM src" +
                                                  retentionClause + " STORAGE " + storage +
                                                  "\n"
                                                  "RULE capture ON result WHEN result[0] = 10 DO DUMP -3 TO 1\n")),
                  "OK");
        compiler compilePlan(plan);
        if (fromConfig) compilePlan.setDefaultRetention({.segments = static_cast<size_t>(segments), .capacity = 1});
        const auto status = compilePlan.compile();
        if (segments == 4) {
          EXPECT_EQ(status, "OK");
        } else {
          const auto origin = fromConfig ? "[storage] default_retention = [1, 3]" : "RETENTION 1 3";
          EXPECT_EQ(status, std::string("Stream 'result' keeps only 3 record(s) on disk under ") + origin +
                                ", but the plan reads 4 record(s) back from it");
        }
      }
    }
  }
}
