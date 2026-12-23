#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>
#include <boost/rational.hpp>

#include "proofOracle.hpp"
#include "rdbResult.hpp"
#include "retractor/lib/compiler.hpp"
#include "retractor/lib/CRSMath.hpp"
#include "retractor/lib/dataModel.hpp"
#include "retractor/lib/executorsmState.hpp"
#include "retractor/lib/processLimits.hpp"
#include "retractor/lib/qTree.hpp"
#include "retractor/lib/RQLParser.hpp"
#include "SOperations.hpp"

// ctest -R '^ut_proofOracle' -V
//
// Zgodnosc SOperations.hpp z dowodami Lean w math_proofs. Twierdzenia o poczatku logicznym, ogonie
// i interwale sa sprawdzane na planie skompilowanym z RQL, bo te wielkosci liczy dopiero compiler
// (computeLogicalOrigin, computeStartupLatency). Nazwa kazdego testu jest nazwa
// twierdzenia (albo definicji z sufiksem _table), ktore sprawdza; powiazanie twierdzen z testami
// trzyma test/proof_manifest.tsv, a jego kompletnosc i swiezosc tablic sprawdza test proof_drift.
//
// Dowody licza na liczbach naturalnych a, b, silnik na interwalach wymiernych. Tablice sa wiec
// sprawdzane takze po przeskalowaniu obu interwalow przez 1/d: wzory zaleza tylko od ilorazu.

using boost::rational;

namespace {

constexpr int kScales[] = {1, 7, 16};

// Dostepnosc rekordu wyjscia n przy ogonie W, liczona wprost z warunku zdarzeniowego
// interleaveReady (InterleaveTailExact.lean), w liczbach calkowitych: po pomnozeniu obu stron
// przez (a+b)/tick interwal A to a(a+b), interwal B to b(a+b), a interwal wyjscia to ab.
bool interleaveReady(std::int64_t a, std::int64_t b, std::int64_t wa, std::int64_t wb, std::int64_t w, std::int64_t n) {
  const std::int64_t progress = n * b / (a + b);
  const bool fromA            = progress != (n + 1) * b / (a + b);
  const std::int64_t index    = fromA ? progress : n - progress;
  const std::int64_t lhs      = (index + 1 + (fromA ? wa : wb)) * (fromA ? a : b) * (a + b);
  return lhs <= (n + 1 + w) * a * b;
}

int hashTail(int a, int b, int wa, int wb, int d = 1) {
  const rational<int> deltaA(a, d);
  const rational<int> deltaB(b, d);
  return static_cast<int>(HashStartupLatency(deltaA, deltaB, wa, wb));
}

void compilePlan(qTree &instance, const std::string &rql) {
  const auto [parseResult, firstKeyword, streamName] = parserRQLString(instance, rql);
  ASSERT_EQ(parseResult, "OK") << rql;
  compiler compilerInstance(instance);
  ASSERT_EQ(compilerInstance.compile(), "OK") << rql;
}

// Pary interwalow a/100 i b/100 w planach przeplotu.
constexpr std::pair<int, int> kPeriodPairs[] = {{1, 1}, {1, 2}, {2, 1}, {3, 5}, {3, 2}, {7, 11}};

// Plan z deklaracjami pa<a>_<b> (interwal a/100) i pb<a>_<b> (interwal b/100) dla kazdej pary
// oraz strumieniami przesunietymi o zadana liczbe rekordow. Przesuniecia sa nazwanymi strumieniami
// SELECT, a nie substratami, wiec factorMatchedHashTimeMoves nie przepisuje przeplotu nad nimi.
class PlanText {
 public:
  PlanText() {
    for (const auto [a, b] : kPeriodPairs)
      text += std::format(
          "DECLARE value INTEGER STREAM pa{0}_{1}, {0}/100 FILE 'a.txt'\n"
          "DECLARE value INTEGER STREAM pb{0}_{1}, {1}/100 FILE 'b.txt'\n",
          a, b);
  }

  std::string shifted(const std::string &source, int by) {
    if (by == 0) return source;
    const std::string name = std::format("{}_sh{}", source, by);
    if (emitted.insert(name).second) text += std::format("SELECT * STREAM {} FROM {}>{}\n", name, source, by);
    return name;
  }

  std::string text;

 private:
  std::set<std::string> emitted;
};

// indexA, indexB (InterleaveCovering.lean) i originReady (CausalShift.lean).
std::int64_t indexA(std::int64_t a, std::int64_t b, std::int64_t n) { return n * b / (a + b); }
std::int64_t indexB(std::int64_t a, std::int64_t b, std::int64_t n) { return n - indexA(a, b, n); }
bool originReady(std::int64_t a, std::int64_t b, std::int64_t oa, std::int64_t ob, std::int64_t n) {
  return oa <= indexA(a, b, n) && ob <= indexB(a, b, n);
}

// Wyemitowany rekord: wartosc pierwszego pola typu INTEGER (-1 dla pola innego typu), chwila slotu,
// w ktorym powstal, i samo pierwsze pole dowolnego typu. NULL nie ma tu wlasnego znacznika: getRow
// zastepuje go wartoscia zastepcza typu pola (nullFallbackValue).
struct Emission {
  int value;
  rational<int> time;
  rdb::descFldVT field;
};

// strumien -> indeks logiczny -> rekord.
using Trace = std::map<std::string, std::map<int, Emission>>;

// Wykonanie planu slot po slocie, tak jak petla executorsm, do chwili horizon. Fizyczny rekord k
// strumienia obliczanego nosi indeks logiczny logicalOrigin + k (dataModel::processRows).
Trace runPlan(qTree &instance, const rational<int> &horizon) {
  auto procOwner  = rdbtest::ok(dataModel::create(instance));
  dataModel &proc = *procOwner;
  pProc           = &proc;  // dumpManager czyta model przez ten wskaznik
  CRationalStreamMath::TimeLine timeline(rdbtest::ok(instance.getAvailableTimeIntervals()));
  rdbtest::ok(proc.processZeroStep());

  Trace trace;
  // Os liczy w int64 (#640); slad zostaje w rational<int>, bo horyzonty tych planow sa male.
  const CRationalStreamMath::TimePoint end(horizon.numerator(), horizon.denominator());
  for (auto now = rdbtest::ok(timeline.getNextTimeSlot()); now <= end; now = rdbtest::ok(timeline.getNextTimeSlot())) {
    // Zbior nazw sluzy filtrowaniu sladu ponizej; processRows bierze maske pozycyjna.
    std::set<std::string> due;
    std::vector<char> dueMask(instance.size(), 0);
    std::map<std::string, size_t> before;
    std::size_t position = 0;
    for (const auto &q : instance) {
      if (timeline.isThisDeltaAwaitCurrentTimeSlot(q.rInterval)) {
        due.insert(q.id);
        dueMask[position] = 1;
        before[q.id]      = proc.qSet.at(q.id)->outputPayload->getRecordsCount();
      }
      ++position;
    }
    rdbtest::ok(proc.processRows(dueMask, now));
    for (const auto &q : instance) {
      if (q.isDeclaration() || !due.contains(q.id)) continue;
      const auto count = proc.qSet.at(q.id)->outputPayload->getRecordsCount();
      if (count == before[q.id]) continue;
      const auto row  = rdbtest::ok(proc.getRow(q.id, 0));
      const int value = std::holds_alternative<int>(row.at(0)) ? std::get<int>(row.at(0)) : -1;
      const rational<int> at(static_cast<int>(now.numerator()), static_cast<int>(now.denominator()));
      trace[q.id][q.logicalOrigin + static_cast<int>(count) - 1] = {value, at, row.at(0)};
    }
  }
  pProc = nullptr;
  return trace;
}

// Katalog na zrodla i artefakty jednego wykonania; usuwany razem z zawartoscia.
constexpr const char *kExecDir = "proofOracle_exec";

// Wykonanie planu z opisu CausalShift.lean dla interwalow a/10 i b/10 oraz przesuniec
// dopasowanych do tempa (i*a = k*b): srcA ma wartosci 1000+n, srcB 2000+n, copyA to srcA
// przepisane, lhs = (srcA>i)#(srcB>k), rhs = (srcA#srcB)>(i+k).
struct ShiftMatchingRun {
  int a, b, i, k;
  qTree instance;
  Trace trace;

  ShiftMatchingRun(int a_, int b_, int m) : a(a_), b(b_), i(m * b_ / std::gcd(a_, b_)), k(m * a_ / std::gcd(a_, b_)) {
    std::filesystem::remove_all(kExecDir);
    std::filesystem::create_directories(kExecDir);
    for (const auto [name, base] : {std::pair{"a.txt", 1000}, std::pair{"b.txt", 2000}}) {
      std::ofstream data(std::filesystem::path(kExecDir) / name);
      for (int n = 0; n < 900; ++n)
        data << base + n << '\n';
    }
    compilePlan(instance, std::format("STORAGE '{0}/'\n"
                                      "DECLARE v INTEGER STREAM srcA, {1}/10 FILE '{0}/a.txt'\n"
                                      "DECLARE v INTEGER STREAM srcB, {2}/10 FILE '{0}/b.txt'\n"
                                      "SELECT * STREAM copyA FROM srcA\n"
                                      "SELECT * STREAM shiftA FROM srcA>{3}\n"
                                      "SELECT * STREAM shiftB FROM srcB>{4}\n"
                                      "SELECT * STREAM lhs FROM shiftA#shiftB\n"
                                      "SELECT * STREAM plain FROM srcA#srcB\n"
                                      "SELECT * STREAM rhs FROM plain>{5}\n",
                                      kExecDir, a, b, i, k, i + k));
    if (!::testing::Test::HasFatalFailure()) trace = runPlan(instance, rational<int>(6 * std::max(a, b)));
    std::filesystem::remove_all(kExecDir);
  }

  std::string describe() const { return std::format("a={} b={} i={} k={}", a, b, i, k); }
};

// Przypadki: (1,2) z ostrym ogonem (tail_can_be_strict), (3,2) i (1,1) z m=2.
constexpr int kShiftMatchingCases[][3] = {{1, 2, 1}, {3, 2, 1}, {1, 1, 2}};

// Warunek dostepnosci affineReady (StartupBoundaries.lean) w liczbach calkowitych: interwal wyjscia
// to p*tick, interwal wejscia q*tick, a rekord n wyjscia czyta rekord read wejscia o ogonie ws.
bool affineReady(std::int64_t p, std::int64_t q, std::int64_t read, std::int64_t ws, std::int64_t w, std::int64_t n) {
  return q * (read + 1 + ws) <= p * (n + 1 + w);
}

// Ogon jest dokladna granica dostepnosci (affineTail_exact): przy W = tail warunek zachodzi dla kazdego
// rekordu od progow N0 = 0 i 7, a przy W = tail-1 pada na ktoryms z nich. Reszta (n*p + c) mod q
// powtarza sie co q rekordow, wiec wystarczy jeden okres od progu.
template <typename Read>
::testing::AssertionResult tailIsExact(int p, int q, int ws, int tail, const Read &read) {
  for (int origin : {0, 7}) {
    bool tailReady    = true;
    bool shorterReady = tail > 0;
    for (int n = origin; n < origin + q; ++n) {
      tailReady    = tailReady && affineReady(p, q, read(n), ws, tail, n);
      shorterReady = shorterReady && affineReady(p, q, read(n), ws, tail - 1, n);
    }
    if (!tailReady) return ::testing::AssertionFailure() << "W=" << tail << " nie wystarcza od N0=" << origin;
    if (shorterReady) return ::testing::AssertionFailure() << "W=" << tail - 1 << " wystarcza od N0=" << origin;
  }
  return ::testing::AssertionSuccess();
}

// affineRead p q c n z tablicy Lean; -1, gdy wiersza nie ma.
int oracleRead(int p, int q, int c, int n) {
  static const auto table = [] {
    std::map<std::array<int, 4>, int> rows;
    for (const auto &row : kAffineReadRows)
      rows[{row.p, row.q, row.c, row.n}] = row.read;
    return rows;
  }();
  const auto it = table.find({p, q, c, n});
  return it == table.end() ? -1 : it->second;
}

// Zredukowany iloraz wyjscia do wejscia p/q, w ktorym liczy sie warunek dostepnosci.
std::pair<int, int> ratioOf(const rational<int> &out, const rational<int> &src) {
  const auto ratio = out / src;
  return {ratio.numerator(), ratio.denominator()};
}

}  // namespace

// Definicje przeplotu i rozplotu (interleaveAt, deinterleaveLeft/Right) wobec Hash, Div i Mod.
TEST(ProofOracle, interleaveAt_table) {
  // covers: soperations.hash.1~1
  for (int d : kScales)
    for (const auto &row : kInterleaveRows) {
      int pos         = -1;
      const bool from = Hash(rational<int>(row.a, d), rational<int>(row.b, d), row.n, pos);
      ASSERT_EQ(from, row.fromB) << "a=" << row.a << " b=" << row.b << " n=" << row.n << " d=" << d;
      ASSERT_EQ(pos, row.pos) << "a=" << row.a << " b=" << row.b << " n=" << row.n << " d=" << d;
    }
}

TEST(ProofOracle, deinterleave_table) {
  // covers: soperations.div.1~1, soperations.mod.1~1
  for (int d : kScales)
    for (const auto &row : kInterleaveRows) {
      const rational<int> deltaA(row.a, d);
      const rational<int> deltaB(row.b, d);
      ASSERT_EQ(Div(deltaA, deltaB, row.n), row.left) << "a=" << row.a << " b=" << row.b << " n=" << row.n << " d=" << d;
      ASSERT_EQ(Mod(deltaA, deltaB, row.n), row.right) << "a=" << row.a << " b=" << row.b << " n=" << row.n << " d=" << d;
    }
}

// Definicja roznicy (rateDiff) wobec Subtract; interwaly w tablicy sa w cwiartkach.
TEST(ProofOracle, rateDiff_table) {
  // covers: soperations.subtract.1~1
  for (int d : kScales)
    for (const auto &row : kSubtractRows)
      ASSERT_EQ(Subtract(rational<int>(row.period, 4 * d), rational<int>(row.target, 4 * d), row.n), row.index)
          << "period=" << row.period << "/4 target=" << row.target << "/4 n=" << row.n << " d=" << d;
}

// Definicja dokladnego ogona przeplotu (exactInterleaveTail) wobec HashStartupLatency.
TEST(ProofOracle, exactInterleaveTail_table) {
  // covers: soperations.hash-startup-latency.1~2
  for (int d : kScales)
    for (const auto &row : kTailRows)
      ASSERT_EQ(hashTail(row.a, row.b, row.wa, row.wb, d), row.tail)
          << "a=" << row.a << " b=" << row.b << " WA=" << row.wa << " WB=" << row.wb << " d=" << d;
}

// Postac zamknieta ogona (exactInterleaveTail_closed): dla wzglednie pierwszych a, b ogon z tablicy
// Lean jest wiekszym z kresow ceil(W_A*(a+b)/b) i ceil(((1+W_B)*(a+b) + a - 1)/a) - 1. Wzor jest tu
// przepisany niezaleznie od SOperations.hpp, wiec test sprawdza wypowiedz twierdzenia, nie silnik.
TEST(ProofOracle, exactInterleaveTail_closed) {
  int checked = 0;
  for (const auto &row : kTailRows) {
    if (std::gcd(row.a, row.b) != 1) continue;
    const int boundA = (row.wa * (row.a + row.b) + row.b - 1) / row.b;
    const int boundB = ((1 + row.wb) * (row.a + row.b) + row.a - 2) / row.a;
    ASSERT_EQ(std::max(boundA, boundB), row.tail) << "a=" << row.a << " b=" << row.b << " WA=" << row.wa << " WB=" << row.wb;
    ++checked;
  }
  EXPECT_GT(checked, 0);
}

// Kazdy rekord A i kazdy rekord B pojawia sie w przeplocie dokladnie raz, w kolejnosci.
TEST(ProofOracle, interleave_sequential_covering) {
  for (int a = 1; a <= 40; ++a)
    for (int b = 1; b <= 40; ++b) {
      int nextA = 0;
      int nextB = 0;
      for (int n = 0; n < 4 * (a + b); ++n) {
        int pos         = -1;
        const bool from = Hash(rational<int>(a, 3), rational<int>(b, 3), n, pos);
        ASSERT_EQ(pos, from ? nextB++ : nextA++) << "a=" << a << " b=" << b << " n=" << n;
      }
      ASSERT_EQ(nextA, 4 * b) << "a=" << a << " b=" << b;
      ASSERT_EQ(nextB, 4 * a) << "a=" << a << " b=" << b;
    }
}

// Selektory rozplotu razem trafiaja w kazdy slot przeplotu dokladnie raz.
TEST(ProofOracle, selectors_bijective) {
  for (int a = 1; a <= 40; ++a)
    for (int b = 1; b <= 40; ++b) {
      const rational<int> deltaA(a, 3);
      const rational<int> deltaB(b, 3);
      const int slots = 4 * (a + b);
      std::vector<int> hits(slots, 0);
      for (int n = 0; Div(deltaA, deltaB, n) < slots; ++n)
        ++hits[Div(deltaA, deltaB, n)];
      for (int n = 0; Mod(deltaA, deltaB, n) < slots; ++n)
        ++hits[Mod(deltaA, deltaB, n)];
      for (int slot = 0; slot < slots; ++slot)
        ASSERT_EQ(hits[slot], 1) << "a=" << a << " b=" << b << " slot=" << slot;
    }
}

// Rozplot odwraca przeplot: slot wskazany przez Div niesie A[n], a slot wskazany przez Mod niesie B[n].
TEST(ProofOracle, deinterleave_inverts_interleave) {
  for (int a = 1; a <= 40; ++a)
    for (int b = 1; b <= 40; ++b) {
      const rational<int> deltaA(a, 3);
      const rational<int> deltaB(b, 3);
      for (int n = 0; n < 3 * (a + b); ++n) {
        int pos = -1;
        ASSERT_FALSE(Hash(deltaA, deltaB, Div(deltaA, deltaB, n), pos)) << "a=" << a << " b=" << b << " n=" << n;
        ASSERT_EQ(pos, n) << "a=" << a << " b=" << b << " n=" << n;
        ASSERT_TRUE(Hash(deltaA, deltaB, Mod(deltaA, deltaB, n), pos)) << "a=" << a << " b=" << b << " n=" << n;
        ASSERT_EQ(pos, n) << "a=" << a << " b=" << b << " n=" << n;
      }
    }
}

// Poczatek przeplotu 3#2 z dowodu: B0 B1 A0 B2 A1 B3 B4 A2 B5 A3.
TEST(ProofOracle, tau_prefix) {
  const std::vector<std::pair<bool, int>> expected{{true, 0}, {true, 1}, {false, 0}, {true, 2}, {false, 1},
                                                   {true, 3}, {true, 4}, {false, 2}, {true, 5}, {false, 3}};
  for (int n = 0; n < static_cast<int>(expected.size()); ++n) {
    int pos = -1;
    EXPECT_EQ(Hash(rational<int>(3), rational<int>(2), n, pos), expected[n].first) << "n=" << n;
    EXPECT_EQ(pos, expected[n].second) << "n=" << n;
  }
}

// Zdarzenia co 3 s (A) i co 2 s (B): slot 6 niesie B4 (chwila 10), a pozniejszy slot 7 niesie
// wczesniejsze zdarzenie A2 (chwila 9).
TEST(ProofOracle, event_order_counterexample) {
  int pos = -1;
  ASSERT_TRUE(Hash(rational<int>(3), rational<int>(2), 6, pos));
  const int eventAt6 = (pos + 1) * 2;
  ASSERT_FALSE(Hash(rational<int>(3), rational<int>(2), 7, pos));
  const int eventAt7 = (pos + 1) * 3;
  EXPECT_EQ(eventAt6, 10);
  EXPECT_EQ(eventAt7, 9);
  EXPECT_LT(eventAt7, eventAt6);
}

// Ogon jest dokladna granica dostepnosci: przy W = ogon warunek zachodzi dla kazdego rekordu
// od dowolnego progu N0, a przy W = ogon-1 pada na ktoryms z nich. Z okresowosci wymagan
// (tailRequirement_period) wystarczy jeden okres a+b od progu.
TEST(ProofOracle, exactInterleaveTail_exact) {
  // covers: soperations.hash-startup-latency.1~2, soperations.hash-startup-latency.3~1
  for (int a = 1; a <= 40; ++a)
    for (int b = 1; b <= 40; ++b)
      for (int wa = 0; wa <= 3; ++wa)
        for (int wb = 0; wb <= 3; ++wb) {
          const int tail = hashTail(a, b, wa, wb, 5);
          for (int origin : {0, 7}) {
            bool tailReady    = true;
            bool shorterReady = tail > 0;
            for (int n = origin; n < origin + a + b; ++n) {
              tailReady    = tailReady && interleaveReady(a, b, wa, wb, tail, n);
              shorterReady = shorterReady && interleaveReady(a, b, wa, wb, tail - 1, n);
            }
            ASSERT_TRUE(tailReady) << "a=" << a << " b=" << b << " WA=" << wa << " WB=" << wb << " N0=" << origin;
            ASSERT_FALSE(shorterReady) << "a=" << a << " b=" << b << " WA=" << wa << " WB=" << wb << " N0=" << origin;
          }
        }
}

// Ogon przeplotu dwoch zrodel deklarowanych (ogon 0) wynosi co najmniej 1, w kazdej skali.
TEST(ProofOracle, exactInterleaveTail_declared_pos) {
  for (int a = 1; a <= 40; ++a)
    for (int b = 1; b <= 40; ++b)
      for (int d : kScales)
        ASSERT_GE(hashTail(a, b, 0, 0, d), 1) << "a=" << a << " b=" << b << " d=" << d;
}

// Przesuniecie dopasowane do tempa (i*a = k*b): slot n przeplotu przesunietych skladowych czyta
// ten sam rekord co slot n+i+k przeplotu nieprzesunietego.
TEST(ProofOracle, shift_matching_values) {
  for (int a = 1; a <= 30; ++a)
    for (int b = 1; b <= 30; ++b)
      for (int m = 1; m <= 3; ++m) {
        const rational<int> deltaA(a, 3);
        const rational<int> deltaB(b, 3);
        const int g = std::gcd(a, b);
        const int i = m * b / g;
        const int k = m * a / g;
        for (int n = 0; n < 3 * (a + b); ++n) {
          int shiftedPos    = -1;
          int plainPos      = -1;
          const bool fromB  = Hash(deltaA, deltaB, n, shiftedPos);
          const bool plainB = Hash(deltaA, deltaB, n + i + k, plainPos);
          ASSERT_EQ(fromB, plainB) << "a=" << a << " b=" << b << " i=" << i << " k=" << k << " n=" << n;
          ASSERT_EQ(shiftedPos + (fromB ? k : i), plainPos) << "a=" << a << " b=" << b << " i=" << i << " k=" << k << " n=" << n;
        }
      }
}

// Przesuniecie dopasowane do tempa (i*a = k*b) wyciagniete przed przeplot nie zmniejsza ogona
// ponizej przesuniecia zastosowanego do skladowych.
TEST(ProofOracle, exact_tail_rewrite) {
  // covers: compiler.compiler.10~1
  for (int a = 1; a <= 20; ++a)
    for (int b = 1; b <= 20; ++b)
      for (int m = 1; m <= 3; ++m) {
        const int g = std::gcd(a, b);
        const int i = m * b / g;
        const int k = m * a / g;
        for (int wa = 0; wa <= 5; ++wa)
          for (int wb = 0; wb <= 5; ++wb)
            ASSERT_LE(std::max(0, hashTail(a, b, wa, wb) - (i + k)), hashTail(a, b, std::max(0, wa - i), std::max(0, wb - k)))
                << "a=" << a << " b=" << b << " i=" << i << " k=" << k << " WA=" << wa << " WB=" << wb;
      }
}

// Nierownosc w exact_tail_rewrite bywa ostra: (A>2)#(B>1) ma ogon 2, a (A#B)>3 ogon 0.
TEST(ProofOracle, tail_can_be_strict) {
  EXPECT_EQ(hashTail(1, 2, 0, 0), 2);
  EXPECT_EQ(std::max(0, hashTail(1, 2, 0, 0) - (2 + 1)), 0);
}

// Roznica o interwale s wybiera z wolniejszego o <= s rekord ceil(n*s/o) (Subtract), a suma czyta
// go z powrotem pod indeksem floor(m*o/s) (Add = sampleIndex): wraca rekord n.
TEST(ProofOracle, resample_roundtrip) {
  for (int d : kScales)
    for (int s = 1; s <= 24; ++s)
      for (int o = 1; o <= s; ++o) {
        const rational<int> source(o, d);
        const rational<int> target(s, d);
        for (int n = 0; n < 50; ++n)
          ASSERT_EQ(Add(source, target, Subtract(source, target, n)), n) << "s=" << s << " o=" << o << " n=" << n << " d=" << d;
      }
}

// Skladowa o interwale sumy jest czytana pod wlasnym indeksem: sampleIndex d d n = n.
TEST(ProofOracle, sample_self) {
  // covers: soperations.add.1~1
  for (int d : kScales)
    for (int p = 1; p <= 24; ++p)
      for (int n = 0; n < 50; ++n)
        ASSERT_EQ(Add(rational<int>(p, d), rational<int>(p, d), n), n) << "p=" << p << " n=" << n << " d=" << d;
}

// A+B i B+A maja ten sam interwal, a kazda skladowa jest czytana pod tym samym indeksem.
TEST(ProofOracle, sum_commutativity) {
  PlanText plan;
  for (const auto [a, b] : kPeriodPairs)
    plan.text += std::format(
        "SELECT * STREAM sab{0}_{1} FROM pa{0}_{1}+pb{0}_{1}\n"
        "SELECT * STREAM sba{0}_{1} FROM pb{0}_{1}+pa{0}_{1}\n",
        a, b);
  qTree instance;
  compilePlan(instance, plan.text);
  ASSERT_FALSE(HasFatalFailure());

  for (const auto [a, b] : kPeriodPairs) {
    const auto periodA = instance.getQuery(std::format("pa{}_{}", a, b)).rInterval;
    const auto periodB = instance.getQuery(std::format("pb{}_{}", a, b)).rInterval;
    const auto sumAB   = instance.getQuery(std::format("sab{}_{}", a, b)).rInterval;
    const auto sumBA   = instance.getQuery(std::format("sba{}_{}", a, b)).rInterval;
    ASSERT_EQ(sumAB, sumBA) << "a=" << a << " b=" << b;
    for (int n = 0; n < 50; ++n) {
      ASSERT_EQ(Add(sumAB, periodA, n), Add(sumBA, periodA, n)) << "a=" << a << " b=" << b << " n=" << n;
      ASSERT_EQ(Add(sumAB, periodB, n), Add(sumBA, periodB, n)) << "a=" << a << " b=" << b << " n=" << n;
    }
  }
}

// Przy DeltaA <= DeltaB suma ma interwal DeltaA, czyta A[n] i B[floor(n*DeltaA/DeltaB)].
TEST(ProofOracle, sum_fast_left) {
  PlanText plan;
  for (const auto [a, b] : kPeriodPairs)
    if (a <= b) plan.text += std::format("SELECT * STREAM sab{0}_{1} FROM pa{0}_{1}+pb{0}_{1}\n", a, b);
  qTree instance;
  compilePlan(instance, plan.text);
  ASSERT_FALSE(HasFatalFailure());

  for (const auto [a, b] : kPeriodPairs) {
    if (a > b) continue;
    const auto periodA = instance.getQuery(std::format("pa{}_{}", a, b)).rInterval;
    const auto periodB = instance.getQuery(std::format("pb{}_{}", a, b)).rInterval;
    const auto sum     = instance.getQuery(std::format("sab{}_{}", a, b)).rInterval;
    ASSERT_EQ(sum, periodA) << "a=" << a << " b=" << b;
    for (int n = 0; n < 50; ++n) {
      ASSERT_EQ(Add(sum, periodA, n), n) << "a=" << a << " b=" << b << " n=" << n;
      ASSERT_EQ(Add(sum, periodB, n), n * a / b) << "a=" << a << " b=" << b << " n=" << n;
    }
  }
}

// (A+B)-DeltaA ma interwal DeltaA i niesie A[n]; tak samo dla B.
TEST(ProofOracle, diff_recovers_sum) {
  PlanText plan;
  for (const auto [a, b] : kPeriodPairs)
    plan.text += std::format(
        "SELECT * STREAM sum{0}_{1} FROM pa{0}_{1}+pb{0}_{1}\n"
        "SELECT * STREAM ra{0}_{1} FROM sum{0}_{1}-{0}/100\n"
        "SELECT * STREAM rb{0}_{1} FROM sum{0}_{1}-{1}/100\n",
        a, b);
  qTree instance;
  compilePlan(instance, plan.text);
  ASSERT_FALSE(HasFatalFailure());

  for (const auto [a, b] : kPeriodPairs) {
    const auto sum     = instance.getQuery(std::format("sum{}_{}", a, b)).rInterval;
    const auto periodA = instance.getQuery(std::format("pa{}_{}", a, b)).rInterval;
    const auto periodB = instance.getQuery(std::format("pb{}_{}", a, b)).rInterval;
    ASSERT_EQ(sum, std::min(periodA, periodB)) << "a=" << a << " b=" << b;
    ASSERT_EQ(instance.getQuery(std::format("ra{}_{}", a, b)).rInterval, periodA) << "a=" << a << " b=" << b;
    ASSERT_EQ(instance.getQuery(std::format("rb{}_{}", a, b)).rInterval, periodB) << "a=" << a << " b=" << b;
    for (int n = 0; n < 50; ++n) {
      ASSERT_EQ(Add(sum, periodA, Subtract(sum, periodA, n)), n) << "a=" << a << " b=" << b << " n=" << n;
      ASSERT_EQ(Add(sum, periodB, Subtract(sum, periodB, n)), n) << "a=" << a << " b=" << b << " n=" << n;
    }
  }
}

// Interwal przeplotu to DeltaA*DeltaB/(DeltaA+DeltaB) i jest dodatni.
TEST(ProofOracle, causalInterleave_interval) {
  PlanText plan;
  for (const auto [a, b] : kPeriodPairs)
    plan.text += std::format("SELECT * STREAM z{0}_{1} FROM pa{0}_{1}#pb{0}_{1}\n", a, b);
  qTree instance;
  compilePlan(instance, plan.text);
  ASSERT_FALSE(HasFatalFailure());

  for (const auto [a, b] : kPeriodPairs) {
    const auto periodA  = instance.getQuery(std::format("pa{}_{}", a, b)).rInterval;
    const auto periodB  = instance.getQuery(std::format("pb{}_{}", a, b)).rInterval;
    const auto interval = instance.getQuery(std::format("z{}_{}", a, b)).rInterval;
    ASSERT_EQ(interval, periodA * periodB / (periodA + periodB)) << "a=" << a << " b=" << b;
    ASSERT_GT(interval, rational<int>(0)) << "a=" << a << " b=" << b;
  }
}

// Przesuniecie >N producenta o origin O i ogonie W: origin O+N, ogon max(0, W-N), najmniejszy
// pokrywajacy dostepnosc starszego rekordu n-N (causalShift_tail_exact); dostepnosc rekordu
// wyniku pociaga dostepnosc czytanego rekordu zrodla (causalShift_available_source).
TEST(ProofOracle, causalShift_tail_exact) {
  qTree instance;
  compilePlan(instance, R"(
        DECLARE value INTEGER STREAM a35, 3/100 FILE 'a.txt'
        DECLARE value INTEGER STREAM b35, 1/20  FILE 'b.txt'
        DECLARE x INTEGER, y INTEGER, z INTEGER STREAM wide, 1/10 FILE 'a.txt'
        SELECT * STREAM mix FROM a35#b35
        SELECT * STREAM wide_shifted FROM wide>1
        SELECT * STREAM win FROM wide_shifted@(1,2)
        SELECT * STREAM mix_1 FROM mix>1
        SELECT * STREAM mix_2 FROM mix>2
        SELECT * STREAM mix_3 FROM mix>3
        SELECT * STREAM mix_5 FROM mix>5
        SELECT * STREAM win_1 FROM win>1
        SELECT * STREAM win_2 FROM win>2
        SELECT * STREAM win_4 FROM win>4
      )");
  ASSERT_FALSE(HasFatalFailure());

  const std::pair<const char *, int> shifts[] = {{"mix", 1}, {"mix", 2}, {"mix", 3}, {"mix", 5},
                                                 {"win", 1}, {"win", 2}, {"win", 4}};
  for (const auto [source, by] : shifts) {
    const auto &src    = instance.getQuery(source);
    const auto &result = instance.getQuery(std::format("{}_{}", source, by));
    const int w        = src.startupLatency;
    ASSERT_GT(w, 0) << source;
    ASSERT_EQ(result.logicalOrigin, src.logicalOrigin + by) << source << ">" << by;
    ASSERT_EQ(result.startupLatency, std::max(0, w - by)) << source << ">" << by;

    int smallest = 0;
    for (int n = result.logicalOrigin; n < result.logicalOrigin + 20; ++n)
      smallest = std::max(smallest, (n - by + 1 + w) - (n + 1));
    ASSERT_EQ(result.startupLatency, smallest) << source << ">" << by;

    for (int n = result.logicalOrigin; n < result.logicalOrigin + 20; ++n)
      for (int slot = n + 1 + result.startupLatency; slot < n + 5 + result.startupLatency; ++slot) {
        ASSERT_LE(src.logicalOrigin, n - by) << source << ">" << by << " n=" << n;
        ASSERT_LE(n - by + 1 + w, slot) << source << ">" << by << " n=" << n << " slot=" << slot;
      }
  }
}

// Origin przeplotu to najmniejszy slot n, od ktorego obie skladowe czytaja rekordy istniejace
// (interleaveOrigin_le_iff); taki slot istnieje (originReady_exists), a od niego w gore kazdy
// slot czyta rekordy zdefiniowane (causalInterleave_inputs_defined).
TEST(ProofOracle, interleaveOrigin_le_iff) {
  PlanText plan;
  for (const auto [a, b] : kPeriodPairs)
    for (int oa = 0; oa <= 3; ++oa)
      for (int ob = 0; ob <= 3; ++ob) {
        const auto left  = plan.shifted(std::format("pa{}_{}", a, b), oa);
        const auto right = plan.shifted(std::format("pb{}_{}", a, b), ob);
        plan.text += std::format("SELECT * STREAM z{}_{}_{}_{} FROM {}#{}\n", a, b, oa, ob, left, right);
      }
  qTree instance;
  compilePlan(instance, plan.text);
  ASSERT_FALSE(HasFatalFailure());

  for (const auto [a, b] : kPeriodPairs)
    for (int oa = 0; oa <= 3; ++oa)
      for (int ob = 0; ob <= 3; ++ob) {
        const int origin = instance.getQuery(std::format("z{}_{}_{}_{}", a, b, oa, ob)).logicalOrigin;
        for (int n = 0; n < origin + 3 * (a + b); ++n)
          ASSERT_EQ(originReady(a, b, oa, ob, n), origin <= n)
              << "a=" << a << " b=" << b << " OA=" << oa << " OB=" << ob << " n=" << n << " origin=" << origin;
      }
}

// Przesuniecia dopasowane do tempa (i*a = k*b) przed przeplotem przesuwaja jego origin o i+k
// (interleaveOrigin_shift), bo gotowosc przesunietych skladowych w slocie n to gotowosc
// nieprzesunietych w slocie n-(i+k) (originReady_shift).
TEST(ProofOracle, interleaveOrigin_shift) {
  struct Case {
    int a, b, oa, ob, i, k;
  };
  std::vector<Case> cases;
  PlanText plan;
  for (const auto [a, b] : kPeriodPairs)
    for (int m = 1; m <= 2; ++m)
      for (int oa = 0; oa <= 1; ++oa)
        for (int ob = 0; ob <= 1; ++ob) {
          const Case c{a, b, oa, ob, m * b / std::gcd(a, b), m * a / std::gcd(a, b)};
          const std::string pa = std::format("pa{}_{}", a, b);
          const std::string pb = std::format("pb{}_{}", a, b);
          const auto plainA    = plan.shifted(pa, c.oa);
          const auto plainB    = plan.shifted(pb, c.ob);
          const auto delayedA  = plan.shifted(pa, c.oa + c.i);
          const auto delayedB  = plan.shifted(pb, c.ob + c.k);
          plan.text += std::format("SELECT * STREAM plain{}_{}_{}_{}_{} FROM {}#{}\n", a, b, m, oa, ob, plainA, plainB);
          plan.text += std::format("SELECT * STREAM delayed{}_{}_{}_{}_{} FROM {}#{}\n", a, b, m, oa, ob, delayedA, delayedB);
          cases.push_back(c);
        }
  qTree instance;
  compilePlan(instance, plan.text);
  ASSERT_FALSE(HasFatalFailure());

  for (const auto &c : cases) {
    const int m         = c.i * std::gcd(c.a, c.b) / c.b;
    const auto suffix   = std::format("{}_{}_{}_{}_{}", c.a, c.b, m, c.oa, c.ob);
    const int plain     = instance.getQuery("plain" + suffix).logicalOrigin;
    const int delayed   = instance.getQuery("delayed" + suffix).logicalOrigin;
    const auto describe = std::format("a={} b={} OA={} OB={} i={} k={}", c.a, c.b, c.oa, c.ob, c.i, c.k);
    ASSERT_EQ(c.i * c.a, c.k * c.b) << describe;
    ASSERT_EQ(delayed, plain + c.i + c.k) << describe;
    for (int n = 0; n < delayed + 3 * (c.a + c.b); ++n)
      ASSERT_EQ(delayed <= n, c.i + c.k <= n && plain <= n - (c.i + c.k)) << describe << " n=" << n;
  }
}

// Wykonany plan: rekord n przesuniecia >i istnieje dokladnie dla n >= i i niesie rekord n-i zrodla.
TEST(ProofOracle, causalShift_read) {
  for (const auto [a, b, m] : kShiftMatchingCases) {
    const ShiftMatchingRun run(a, b, m);
    ASSERT_FALSE(HasFatalFailure());
    const auto &copyA  = run.trace.at("copyA");
    const auto &shiftA = run.trace.at("shiftA");
    ASSERT_EQ(copyA.begin()->first, 0) << run.describe();
    for (const auto &[n, record] : copyA)
      ASSERT_EQ(record.value, 1000 + n) << run.describe() << " n=" << n;
    ASSERT_GE(shiftA.size(), 10U) << run.describe();
    ASSERT_EQ(shiftA.begin()->first, run.i) << run.describe();
    for (const auto &[n, record] : shiftA)
      ASSERT_EQ(record.value, copyA.at(n - run.i).value) << run.describe() << " n=" << n;
  }
}

// Wykonany plan: (A>i)#(B>k) i (A#B)>(i+k) zaczynaja od tego samego indeksu i niosa te same rekordy.
TEST(ProofOracle, causal_shift_matching_read) {
  // covers: compiler.compiler.10~1
  for (const auto [a, b, m] : kShiftMatchingCases) {
    const ShiftMatchingRun run(a, b, m);
    ASSERT_FALSE(HasFatalFailure());
    const auto &lhs = run.trace.at("lhs");
    const auto &rhs = run.trace.at("rhs");
    ASSERT_GE(lhs.size(), 10U) << run.describe();
    ASSERT_EQ(lhs.begin()->first, rhs.begin()->first) << run.describe();
    int common = 0;
    for (const auto &[n, record] : lhs) {
      if (!rhs.contains(n)) continue;
      ASSERT_NE(record.value, -1) << run.describe() << " n=" << n;
      ASSERT_EQ(record.value, rhs.at(n).value) << run.describe() << " n=" << n;
      ++common;
    }
    ASSERT_GE(common, 10) << run.describe();
  }
}

// Wykonany plan: obie strony maja ten sam interwal, origin i rekordy, prawa ma ogon nie dluzszy,
// a kazdy rekord dostepny po lewej jest juz dostepny po prawej.
TEST(ProofOracle, causal_shift_matching) {
  for (const auto [a, b, m] : kShiftMatchingCases) {
    ShiftMatchingRun run(a, b, m);
    ASSERT_FALSE(HasFatalFailure());
    const auto &lhsQry = run.instance.getQuery("lhs");
    const auto &rhsQry = run.instance.getQuery("rhs");
    ASSERT_EQ(lhsQry.rInterval, rhsQry.rInterval) << run.describe();
    ASSERT_EQ(lhsQry.logicalOrigin, rhsQry.logicalOrigin) << run.describe();
    ASSERT_LE(rhsQry.startupLatency, lhsQry.startupLatency) << run.describe();

    const auto &lhs = run.trace.at("lhs");
    const auto &rhs = run.trace.at("rhs");
    ASSERT_GE(lhs.size(), 10U) << run.describe();
    ASSERT_EQ(lhs.begin()->first, lhsQry.logicalOrigin) << run.describe();
    ASSERT_EQ(rhs.begin()->first, rhsQry.logicalOrigin) << run.describe();
    for (const auto &[n, record] : lhs) {
      ASSERT_TRUE(rhs.contains(n)) << run.describe() << " n=" << n;
      ASSERT_EQ(record.value, rhs.at(n).value) << run.describe() << " n=" << n;
      ASSERT_LE(rhs.at(n).time, record.time) << run.describe() << " n=" << n;
    }
  }
}

// Nad zrodlami deklarowanymi lhs niesie caly ogon przeplotu W, a rhs max(0, W - L). Cisza rozni sie
// o min(W, L) i o tyle slotow wyjscia wczesniej pojawia sie pierwszy rekord rhs (most G3, #353).
TEST(ProofOracle, causal_shift_matching_declared) {
  for (const auto [a, b, m] : kShiftMatchingCases) {
    ShiftMatchingRun run(a, b, m);
    ASSERT_FALSE(HasFatalFailure());
    const auto &lhsQry = run.instance.getQuery("lhs");
    const auto &rhsQry = run.instance.getQuery("rhs");
    const int w        = run.instance.getQuery("plain").startupLatency;
    const int shift    = run.i + run.k;
    ASSERT_GE(w, 1) << run.describe();
    ASSERT_EQ(lhsQry.startupLatency, w) << run.describe();
    ASSERT_EQ(rhsQry.startupLatency, std::max(0, w - shift)) << run.describe();
    ASSERT_EQ(lhsQry.logicalOrigin + lhsQry.startupLatency, rhsQry.logicalOrigin + rhsQry.startupLatency + std::min(w, shift))
        << run.describe();

    const auto &lhs = run.trace.at("lhs");
    const auto &rhs = run.trace.at("rhs");
    ASSERT_FALSE(lhs.empty()) << run.describe();
    ASSERT_FALSE(rhs.empty()) << run.describe();
    ASSERT_EQ(lhs.begin()->second.time - rhs.begin()->second.time, std::min(w, shift) * lhsQry.rInterval) << run.describe();
  }
}

// ===== Granice rozruchowe operatorow afinicznych (StartupBoundaries.lean) =====
//
// Rekord n wyjscia czyta rekord affineRead p q c n = (n*p + c)/q wejscia, a p/q to iloraz interwalu
// wyjscia do interwalu wejscia. Podstawienia map silnika sa w naglowku StartupBoundaries.lean.

namespace {

// Plan z deklaracjami TEXTFILE dodawanymi na zadanie i przesunieciami jako nazwanymi strumieniami
// SELECT, jak w PlanText.
class SourcePlan {
 public:
  std::string source(const std::string &name, const std::string &interval, const std::string &fields = "value INTEGER") {
    if (emitted.insert(name).second) text += std::format("DECLARE {} STREAM {}, {} TEXTFILE 'a.txt'\n", fields, name, interval);
    return name;
  }

  std::string shifted(const std::string &source, int by) {
    if (by == 0) return source;
    const std::string name = std::format("{}_sh{}", source, by);
    if (emitted.insert(name).second) text += std::format("SELECT * STREAM {} FROM {}>{}\n", name, source, by);
    return name;
  }

  std::string text;

 private:
  std::set<std::string> emitted;
};

// Pary (u, v) z u + v <= 8, czyli w zakresie kAffineReadRows dla Div i Mod.
constexpr std::pair<int, int> kSplitPairs[] = {{1, 1}, {1, 2}, {2, 1}, {2, 3}, {3, 2}, {1, 7}, {5, 3}, {3, 4}};

}  // namespace

// Mapa sumy: skladowa o interwale q czytana przez wyjscie o interwale p, c = 0.
TEST(ProofOracle, addRead_eq) {
  // covers: soperations.add.1~1
  for (int d : kScales)
    for (const auto &row : kAffineReadRows)
      if (row.c == 0)
        ASSERT_EQ(Add(rational<int>(row.p, d), rational<int>(row.q, d), row.n), row.read)
            << "p=" << row.p << " q=" << row.q << " n=" << row.n << " d=" << d;
}

// Mapa roznicy: zrodlo o interwale q, wynik o interwale p, c = q-1.
TEST(ProofOracle, subtractRead_eq) {
  // covers: soperations.subtract.1~1
  for (int d : kScales)
    for (const auto &row : kAffineReadRows)
      if (row.c == row.q - 1)
        ASSERT_EQ(Subtract(rational<int>(row.q, d), rational<int>(row.p, d), row.n), row.read)
            << "p=" << row.p << " q=" << row.q << " n=" << row.n << " d=" << d;
}

// Mapa Theta: Div(u, v, n) przy p = u + v, q = v, c = u + v - 1.
TEST(ProofOracle, thetaRead_eq) {
  // covers: soperations.div.1~1
  for (int d : kScales)
    for (const auto &row : kAffineReadRows)
      if (row.p > row.q && row.c == row.p - 1)
        ASSERT_EQ(Div(rational<int>(row.p - row.q, d), rational<int>(row.q, d), row.n), row.read)
            << "u=" << row.p - row.q << " v=" << row.q << " n=" << row.n << " d=" << d;
}

// Mapa ~Theta: Mod(v, u, n) przy p = u + v, q = v, c = 0 (u/v = Delta/Delta_a).
TEST(ProofOracle, nthetaRead_eq) {
  // covers: soperations.mod.1~1
  for (int d : kScales)
    for (const auto &row : kAffineReadRows)
      if (row.p > row.q && row.c == 0)
        ASSERT_EQ(Mod(rational<int>(row.q, d), rational<int>(row.p - row.q, d), row.n), row.read)
            << "u=" << row.p - row.q << " v=" << row.q << " n=" << row.n << " d=" << d;
}

// Postac zamknieta ogona (affineTail_eq_phase, phaseStartupLatency_eq_engine): affineTail p q c Ws to
// PhaseStartupLatency((c - c mod g)/q, p/q, Ws) silnika, g = gcd(p, q).
TEST(ProofOracle, affineTail_table) {
  // covers: soperations.phase-startup-latency.1~1
  for (const auto &row : kAffineTailRows) {
    const int g = std::gcd(row.p, row.q);
    ASSERT_EQ(PhaseStartupLatency(rational<int>(row.c - row.c % g, row.q), rational<int>(row.p, row.q), row.ws), row.tail)
        << "p=" << row.p << " q=" << row.q << " c=" << row.c << " Ws=" << row.ws;
  }
}

// PhaseStartupLatency jest dokladna granica dostepnosci dla dowolnej stalej c, takze poza tablica.
TEST(ProofOracle, affineTail_exact) {
  for (int p = 1; p <= 16; ++p)
    for (int q = 1; q <= 16; ++q)
      for (int c = 0; c <= p + q; ++c)
        for (int ws = 0; ws <= 3; ++ws) {
          const int g    = std::gcd(p, q);
          const int tail = PhaseStartupLatency(rational<int>(c - c % g, q), rational<int>(p, q), ws);
          ASSERT_TRUE(tailIsExact(p, q, ws, tail, [&](int n) { return (n * p + c) / q; }))
              << "p=" << p << " q=" << q << " c=" << c << " Ws=" << ws;
        }
}

// Ogon sumy wzgledem skladowej: AddStartupLatency(q, p, Ws) = affineTail p q 0 Ws.
TEST(ProofOracle, addTail_eq) {
  // covers: soperations.add-startup-latency.1~1
  for (int d : kScales)
    for (const auto &row : kAffineTailRows)
      if (row.c == 0)
        ASSERT_EQ(AddStartupLatency(rational<int>(row.q, d), rational<int>(row.p, d), row.ws), row.tail)
            << "p=" << row.p << " q=" << row.q << " Ws=" << row.ws << " d=" << d;
}

// Ogon roznicy: SubtractStartupLatency jest affineTail p q (q-1) Ws i dokladna granica dostepnosci.
TEST(ProofOracle, subtractTail_exact) {
  // covers: soperations.subtract-startup-latency.1~1
  for (int d : kScales)
    for (const auto &row : kAffineTailRows)
      if (row.c == row.q - 1)
        ASSERT_EQ(SubtractStartupLatency(rational<int>(row.q, d), rational<int>(row.p, d), row.ws), row.tail)
            << "p=" << row.p << " q=" << row.q << " Ws=" << row.ws << " d=" << d;
  for (int p = 1; p <= 24; ++p)
    for (int q = 1; q <= 24; ++q)
      for (int ws = 0; ws <= 3; ++ws) {
        const rational<int> source(q, 5);
        const rational<int> target(p, 5);
        const int tail = SubtractStartupLatency(source, target, ws);
        ASSERT_TRUE(tailIsExact(p, q, ws, tail, [&](int n) { return Subtract(source, target, n); }))
            << "p=" << p << " q=" << q << " Ws=" << ws;
      }
}

// Ogon Theta nad przeplotem (Delta_s = Delta*Delta_b/(Delta + Delta_b)): ThetaStartupLatency jest
// affineTail (u+v) v (u+v-1) Ws i dokladna granica dostepnosci przy odczycie Div.
TEST(ProofOracle, thetaTail_exact) {
  // covers: soperations.theta-startup-latency.1~1
  for (int d : kScales)
    for (const auto &row : kAffineTailRows)
      if (row.p > row.q && row.c == row.p - 1) {
        const rational<int> delta(row.p - row.q, d);
        const rational<int> deltaB(row.q, d);
        ASSERT_EQ(ThetaStartupLatency(delta * deltaB / (delta + deltaB), delta, deltaB, row.ws), row.tail)
            << "u=" << row.p - row.q << " v=" << row.q << " Ws=" << row.ws << " d=" << d;
      }
  for (int u = 1; u <= 16; ++u)
    for (int v = 1; v <= 16; ++v)
      for (int ws = 0; ws <= 3; ++ws) {
        const rational<int> delta(u, 5);
        const rational<int> deltaB(v, 5);
        const int tail = ThetaStartupLatency(delta * deltaB / (delta + deltaB), delta, deltaB, ws);
        ASSERT_TRUE(tailIsExact(u + v, v, ws, tail, [&](int n) { return Div(delta, deltaB, n); }))
            << "u=" << u << " v=" << v << " Ws=" << ws;
      }
}

// Ogon ~Theta nad przeplotem: NThetaStartupLatency jest affineTail (u+v) v 0 Ws i dokladna granica
// dostepnosci przy odczycie Mod(Delta_a, Delta, n), u/v = Delta/Delta_a.
TEST(ProofOracle, nthetaTail_exact) {
  // covers: soperations.n-theta-startup-latency.1~1
  for (int d : kScales)
    for (const auto &row : kAffineTailRows)
      if (row.p > row.q && row.c == 0) {
        const rational<int> delta(row.p - row.q, d);
        const rational<int> deltaA(row.q, d);
        ASSERT_EQ(NThetaStartupLatency(delta * deltaA / (delta + deltaA), delta, row.ws), row.tail)
            << "u=" << row.p - row.q << " v=" << row.q << " Ws=" << row.ws << " d=" << d;
      }
  for (int u = 1; u <= 16; ++u)
    for (int v = 1; v <= 16; ++v)
      for (int ws = 0; ws <= 3; ++ws) {
        const rational<int> delta(u, 5);
        const rational<int> deltaA(v, 5);
        const int tail = NThetaStartupLatency(delta * deltaA / (delta + deltaA), delta, ws);
        ASSERT_TRUE(tailIsExact(u + v, v, ws, tail, [&](int n) { return Mod(deltaA, delta, n); }))
            << "u=" << u << " v=" << v << " Ws=" << ws;
      }
}

// Ogon okna AGSE @(h, w) nad zrodlem o F polach: AgseStartupLatency(F, h, Ws) = affineTail h F 0 Ws,
// dokladna granica dostepnosci przy odczycie floor(n*h/F) najnowszego pola okna.
TEST(ProofOracle, agseTail_exact) {
  // covers: soperations.agse-startup-latency.1~1
  for (const auto &row : kAffineTailRows)
    if (row.c == 0)
      ASSERT_EQ(AgseStartupLatency(row.q, row.p, row.ws), row.tail) << "F=" << row.q << " h=" << row.p << " Ws=" << row.ws;
  for (int f = 1; f <= 16; ++f)
    for (int h = 1; h <= 16; ++h)
      for (int ws = 0; ws <= 3; ++ws) {
        const int tail = static_cast<int>(AgseStartupLatency(f, h, ws));
        ASSERT_TRUE(tailIsExact(h, f, ws, tail, [&](int n) { return n * h / f; })) << "F=" << f << " h=" << h << " Ws=" << ws;
      }
}

// Theta nad przeplotem a#b z argumentem b/100 ma interwal a/100, a iloraz interwalu wyniku do interwalu
// wejscia wynosi (u+v)/v przy u/v = Delta/Delta_b po skroceniu.
TEST(ProofOracle, theta_ratio) {
  SourcePlan plan;
  for (const auto [a, b] : kPeriodPairs) {
    const auto pa = plan.source(std::format("pa{}_{}", a, b), std::format("{}/100", a));
    const auto pb = plan.source(std::format("pb{}_{}", a, b), std::format("{}/100", b));
    plan.text += std::format("SELECT * STREAM z{0}_{1} FROM {2}#{3}\n", a, b, pa, pb);
    plan.text += std::format("SELECT * STREAM t{0}_{1} FROM z{0}_{1}&{1}/100\n", a, b);
  }
  qTree instance;
  compilePlan(instance, plan.text);
  ASSERT_FALSE(HasFatalFailure());

  for (const auto [a, b] : kPeriodPairs) {
    const auto source = instance.getQuery(std::format("z{}_{}", a, b)).rInterval;
    const auto result = instance.getQuery(std::format("t{}_{}", a, b)).rInterval;
    const rational<int> deltaB(b, 100);
    ASSERT_EQ(result, rational<int>(a, 100)) << "a=" << a << " b=" << b;
    const auto span = result / deltaB;
    ASSERT_EQ(result / source, rational<int>(span.numerator() + span.denominator(), span.denominator()))
        << "a=" << a << " b=" << b;
  }
}

// Rozploty nad wejsciem, ktore nie jest przeplotem (#651): zrodlo o dowolnym interwale, suma, okno AGSE
// i inny rozplot. Wejscie ma interwal s, argument o > s; kompilator nadaje wynikowi interwal
// s*o/(o-s) (resolveStreamIntervals), z czego wynika hipoteza theta_ratio (dehash_interval_inverse).
namespace {

// Ilorazy argumentu do interwalu wejscia, o/s > 1.
constexpr std::pair<int, int> kDehashSpans[] = {{2, 1}, {3, 2}, {7, 4}, {10, 9}, {5, 1}};

struct DehashCase {
  std::string id;
  std::string input;
  rational<int> argument;
  bool theta;  // Theta (&) albo ~Theta (%)
};

std::vector<DehashCase> compileDehashPlan(qTree &instance) {
  SourcePlan plan;
  std::vector<std::string> inputs;
  // Zrodla o interwalach, ktore nie powstaly z ustalonych skladowych; 1/360 jak potok EKG.
  for (const char *interval : {"1/360", "1/10", "3/100", "2/7", "5/12"})
    inputs.push_back(plan.source(std::format("ds{}", inputs.size()), interval));
  // Suma przeplotu z jego przesunieciem: wezel sumy o ogonie przeplotu (>= 1).
  for (const auto [a, b] : {std::pair{1, 2}, std::pair{3, 5}}) {
    const auto pa  = plan.source(std::format("dpa{}_{}", a, b), std::format("{}/100", a));
    const auto pb  = plan.source(std::format("dpb{}_{}", a, b), std::format("{}/100", b));
    const auto mix = std::format("dh{}_{}", a, b);
    plan.text += std::format("SELECT * STREAM {} FROM {}#{}\n", mix, pa, pb);
    inputs.push_back(std::format("dsum{}_{}", a, b));
    plan.text += std::format("SELECT * STREAM {} FROM {}+{}\n", inputs.back(), mix, plan.shifted(mix, 1));
  }
  // Okno AGSE: poczatek 2, ogon 0.
  inputs.push_back("dwin");
  plan.text += "SELECT * STREAM dwin FROM ds1@(1,3)\n";
  // Rozplot nad suma: wejscie z ogonem, samo bedace rozplotem.
  inputs.push_back("dnest");
  plan.text += "SELECT * STREAM dnest FROM dsum1_2&3/100\n";

  qTree probe;
  compilePlan(probe, plan.text);
  if (::testing::Test::HasFatalFailure()) return {};

  std::vector<DehashCase> cases;
  for (const auto &input : inputs) {
    const auto s = probe.getQuery(input).rInterval;
    for (const auto [k, j] : kDehashSpans) {
      const rational<int> o = s * rational<int>(k, j);
      for (bool theta : {true, false}) {
        cases.push_back({std::format("{}_{}_{}{}", theta ? "dt" : "dm", input, k, j), input, o, theta});
        plan.text += std::format("SELECT * STREAM {} FROM {}{}{}/{}\n", cases.back().id, input, theta ? '&' : '%', o.numerator(),
                                 o.denominator());
      }
    }
  }
  compilePlan(instance, plan.text);
  return cases;
}

// Ogon rozplotu nad dowolnym wejsciem jest dokladna granica dostepnosci przy mapie odczytu Div albo Mod
// i ilorazie (u+v)/v, u/v = t/o (theta_leastTail_compiler, ntheta_leastTail_compiler).
void checkDehashTails(bool theta) {
  qTree instance;
  const auto cases = compileDehashPlan(instance);
  ASSERT_FALSE(::testing::Test::HasFatalFailure());
  int withTail = 0;
  int checked  = 0;
  for (const auto &c : cases) {
    if (c.theta != theta) continue;
    const auto &node  = instance.getQuery(c.id);
    const auto &input = instance.getQuery(c.input);
    ASSERT_EQ(node.lProgram.back().getCommandID(), theta ? STREAM_DEHASH_DIV : STREAM_DEHASH_MOD) << c.id;
    ASSERT_EQ(node.lProgram.begin()->getStr_(), c.input) << c.id;
    // theta_ratio_compiler, dehash_ticks: t/s = (u+v)/v dla skroconego u/v = t/o.
    const auto span   = node.rInterval / c.argument;
    const int u       = span.numerator();
    const int v       = span.denominator();
    const auto [p, q] = ratioOf(node.rInterval, input.rInterval);
    ASSERT_EQ(p, u + v) << c.id;
    ASSERT_EQ(q, v) << c.id;
    // Mapa odczytu silnika to affineRead (u+v) v c n (thetaRead_eq, nthetaRead_eq).
    const int offset = theta ? u + v - 1 : 0;
    const auto read  = [&](int n) {
      return static_cast<int>(theta ? Div(node.rInterval, c.argument, n) : Mod(c.argument, node.rInterval, n));
    };
    for (int n = 0; n < 24; ++n)
      ASSERT_EQ(read(n), (n * (u + v) + offset) / v) << c.id << " n=" << n;
    ASSERT_TRUE(tailIsExact(u + v, v, input.startupLatency, node.startupLatency, read)) << c.id;
    withTail += input.startupLatency > 0;
    ++checked;
  }
  EXPECT_EQ(2 * checked, static_cast<int>(cases.size()));
  EXPECT_GT(withTail, 0);
}

}  // namespace

// Regula interwalu kompilatora: wynik rozplotu ma interwal s*o/(o-s), a wejscie spelnia wtedy
// s = t*o/(t+o) (dehash_interval_inverse, dehash_hso); przy o <= s kompilator odmawia planu.
TEST(ProofOracle, dehash_interval_inverse) {
  qTree instance;
  const auto cases = compileDehashPlan(instance);
  ASSERT_FALSE(HasFatalFailure());
  // Dziewiec wejsc, piec ilorazow, dwa rozploty.
  ASSERT_EQ(cases.size(), 9 * 2 * std::size(kDehashSpans));
  for (const auto &c : cases) {
    const auto s = instance.getQuery(c.input).rInterval;
    const auto t = instance.getQuery(c.id).rInterval;
    ASSERT_EQ(t, s * c.argument / (c.argument - s)) << c.id;
    ASSERT_EQ(s, t * c.argument / (t + c.argument)) << c.id;
  }
  for (const char *op : {"&", "%"})
    for (const char *argument : {"1/10", "1/20"}) {
      qTree refused;
      const auto text = std::format(
          "DECLARE value INTEGER STREAM src, 1/10 TEXTFILE 'a.txt'\n"
          "SELECT * STREAM out FROM src{}{}\n",
          op, argument);
      const auto [parseResult, firstKeyword, streamName] = parserRQLString(refused, text);
      ASSERT_EQ(parseResult, "OK") << text;
      compiler compilerInstance(refused);
      EXPECT_NE(compilerInstance.compile(), "OK") << text;
    }
}

TEST(ProofOracle, theta_leastTail_compiler) {
  // covers: soperations.theta-startup-latency.1~1
  checkDehashTails(true);
}

TEST(ProofOracle, ntheta_leastTail_compiler) {
  // covers: soperations.n-theta-startup-latency.1~1
  checkDehashTails(false);
}

// Ogon sumy w skompilowanym planie to maksimum ogonow wzgledem skladowych i dokladna granica
// dostepnosci obu skladowych jednoczesnie (sumTail_exact). Skladowe przeplotu maja ogon >= 1.
TEST(ProofOracle, sumTail_exact) {
  SourcePlan plan;
  std::vector<std::string> sums;
  for (const auto [a, b] : kPeriodPairs) {
    const auto pa  = plan.source(std::format("pa{}_{}", a, b), std::format("{}/100", a));
    const auto pb  = plan.source(std::format("pb{}_{}", a, b), std::format("{}/100", b));
    const auto mix = std::format("h{}_{}", a, b);
    plan.text += std::format("SELECT * STREAM {} FROM {}#{}\n", mix, pa, pb);
    const auto mixShifted                             = plan.shifted(mix, 1);
    const std::pair<std::string, std::string> parts[] = {{pa, pb}, {mix, pa}, {pb, mix}, {mixShifted, pb}};
    for (const auto &[left, right] : parts) {
      sums.push_back(std::format("s{}", sums.size()));
      plan.text += std::format("SELECT * STREAM {} FROM {}+{}\n", sums.back(), left, right);
    }
  }
  // Obie skladowe z ogonem.
  for (const auto &[left, right] : {std::pair{"h1_2", "h3_2"}, std::pair{"h7_11", "h3_5"}}) {
    sums.push_back(std::format("s{}", sums.size()));
    plan.text += std::format("SELECT * STREAM {} FROM {}+{}\n", sums.back(), left, right);
  }
  qTree instance;
  compilePlan(instance, plan.text);
  ASSERT_FALSE(HasFatalFailure());

  int withTail = 0;
  for (const auto &id : sums) {
    const auto &sum = instance.getQuery(id);
    ASSERT_EQ(sum.lProgram.back().getCommandID(), STREAM_ADD) << id;
    const auto &first  = instance.getQuery(sum.lProgram.begin()->getStr_());
    const auto &second = instance.getQuery(std::next(sum.lProgram.begin())->getStr_());
    const int w        = sum.startupLatency;
    withTail += first.startupLatency > 0 || second.startupLatency > 0;
    for (int origin : {sum.logicalOrigin, sum.logicalOrigin + 7}) {
      bool tailReady    = true;
      bool shorterReady = w > 0;
      for (const query *part : {&first, &second}) {
        const auto [p, q] = ratioOf(sum.rInterval, part->rInterval);
        for (int n = origin; n < origin + q; ++n) {
          const int read = Add(sum.rInterval, part->rInterval, n);
          tailReady      = tailReady && affineReady(p, q, read, part->startupLatency, w, n);
          shorterReady   = shorterReady && affineReady(p, q, read, part->startupLatency, w - 1, n);
        }
      }
      ASSERT_TRUE(tailReady) << id << " W=" << w << " N0=" << origin;
      ASSERT_FALSE(shorterReady) << id << " W=" << w << " N0=" << origin;
    }
  }
  EXPECT_GT(withTail, 0);
}

// Poczatek roznicy, Theta i ~Theta nad zrodlem o poczatku o to najmniejsze n z o <= affineRead n
// (affineOrigin_le_iff, firstIndexReaching w computeLogicalOrigin); mapy z tablicy Lean.
TEST(ProofOracle, affineOrigin_le_iff) {
  struct Case {
    std::string id;
    int p, q, c, o;
  };
  std::vector<Case> cases;
  SourcePlan plan;
  // Interwaly zrodla q/100 i roznicy p/100, q <= p.
  constexpr std::pair<int, int> kSubtractPairs[] = {{1, 2}, {2, 3}, {3, 3}, {3, 5}, {2, 7}, {4, 6}, {3, 8}};
  for (int o = 0; o <= 3; ++o) {
    for (const auto [q, p] : kSubtractPairs) {
      const auto src = plan.shifted(plan.source(std::format("src{}", q), std::format("{}/100", q)), o);
      cases.push_back({std::format("d{}_{}_{}", q, p, o), p, q, q - 1, o});
      plan.text += std::format("SELECT * STREAM {} FROM {}-{}/100\n", cases.back().id, src, p);
    }
    for (const auto [u, v] : kSplitPairs) {
      const auto mix = plan.shifted(plan.source(std::format("c{}_{}", u, v), std::format("{}/{}", u * v, 100 * (u + v))), o);
      cases.push_back({std::format("t{}_{}_{}", u, v, o), u + v, v, u + v - 1, o});
      plan.text += std::format("SELECT * STREAM {} FROM {}&{}/100\n", cases.back().id, mix, v);
      cases.push_back({std::format("m{}_{}_{}", u, v, o), u + v, v, 0, o});
      plan.text += std::format("SELECT * STREAM {} FROM {}%{}/100\n", cases.back().id, mix, v);
    }
  }
  qTree instance;
  compilePlan(instance, plan.text);
  ASSERT_FALSE(HasFatalFailure());

  for (const auto &c : cases) {
    const auto &node = instance.getQuery(c.id);
    const auto &src  = instance.getQuery(node.lProgram.begin()->getStr_());
    ASSERT_EQ(src.logicalOrigin, c.o) << c.id;
    ASSERT_EQ(node.rInterval / src.rInterval, rational<int>(c.p, c.q)) << c.id;
    ASSERT_LT(node.logicalOrigin, 24) << c.id;
    for (int n = 0; n < 24; ++n) {
      const int read = oracleRead(c.p, c.q, c.c, n);
      ASSERT_NE(read, -1) << c.id << " n=" << n;
      ASSERT_EQ(node.logicalOrigin <= n, c.o <= read) << c.id << " n=" << n << " origin=" << node.logicalOrigin;
    }
  }
}

// Poczatek sumy to maksimum progow skladowych (sumOrigin_le_iff); mapy Add z tablicy Lean.
TEST(ProofOracle, sumOrigin_le_iff) {
  constexpr std::pair<int, int> pairs[] = {{1, 1}, {1, 2}, {2, 1}, {3, 5}, {3, 2}, {4, 6}};
  SourcePlan plan;
  for (const auto [a, b] : pairs)
    for (int oa = 0; oa <= 3; ++oa)
      for (int ob = 0; ob <= 3; ++ob) {
        const auto left  = plan.shifted(plan.source(std::format("pa{}_{}", a, b), std::format("{}/100", a)), oa);
        const auto right = plan.shifted(plan.source(std::format("pb{}_{}", a, b), std::format("{}/100", b)), ob);
        plan.text += std::format("SELECT * STREAM s{}_{}_{}_{} FROM {}+{}\n", a, b, oa, ob, left, right);
      }
  qTree instance;
  compilePlan(instance, plan.text);
  ASSERT_FALSE(HasFatalFailure());

  for (const auto [a, b] : pairs)
    for (int oa = 0; oa <= 3; ++oa)
      for (int ob = 0; ob <= 3; ++ob) {
        const auto id   = std::format("s{}_{}_{}_{}", a, b, oa, ob);
        const int fast  = std::min(a, b);
        const int start = instance.getQuery(id).logicalOrigin;
        ASSERT_EQ(instance.getQuery(id).rInterval, rational<int>(fast, 100)) << id;
        ASSERT_LT(start, 24) << id;
        for (int n = 0; n < 24; ++n) {
          const int readA = oracleRead(fast, a, 0, n);
          const int readB = oracleRead(fast, b, 0, n);
          ASSERT_NE(readA, -1) << id << " n=" << n;
          ASSERT_NE(readB, -1) << id << " n=" << n;
          ASSERT_EQ(start <= n, oa <= readA && ob <= readB) << id << " n=" << n << " origin=" << start;
        }
      }
}

// agseOrigin F h w Os z tablicy Lean to AgseLogicalOrigin silnika (sufit z agseOrigin_eq_ceil), dla
// dodatniej i ujemnej dlugosci okna.
TEST(ProofOracle, agseOrigin_eq_ceil) {
  // covers: soperations.agse-logical-origin.1~1
  for (const auto &row : kAgseOriginRows) {
    ASSERT_EQ(AgseLogicalOrigin(row.f, row.h, row.w, row.os), row.origin)
        << "F=" << row.f << " h=" << row.h << " w=" << row.w << " Os=" << row.os;
    ASSERT_EQ(AgseLogicalOrigin(row.f, row.h, -row.w, row.os), row.origin)
        << "F=" << row.f << " h=" << row.h << " w=-" << row.w << " Os=" << row.os;
  }
}

// Poczatek okna w skompilowanym planie: O <= n dokladnie wtedy, gdy Os*F + |w| - 1 <= n*h
// (agseOrigin_le_iff), i O jest wartoscia agseOrigin z tablicy Lean.
TEST(ProofOracle, agseOrigin_le_iff) {
  constexpr const char *kFields[] = {"x INTEGER", "x INTEGER, y INTEGER", "x INTEGER, y INTEGER, z INTEGER"};
  constexpr int kSteps[]          = {1, 2, 3, 5};
  constexpr int kLengths[]        = {1, 2, 4, -3};
  SourcePlan plan;
  for (int f = 1; f <= 3; ++f)
    for (int os = 0; os <= 3; ++os) {
      const auto src = plan.shifted(plan.source(std::format("wide{}", f), "1/10", kFields[f - 1]), os);
      for (int h : kSteps)
        for (std::size_t l = 0; l < std::size(kLengths); ++l)
          plan.text += std::format("SELECT * STREAM w{}_{}_{}_{} FROM {}@({},{})\n", f, os, h, l, src, h, kLengths[l]);
    }
  qTree instance;
  compilePlan(instance, plan.text);
  ASSERT_FALSE(HasFatalFailure());

  for (int f = 1; f <= 3; ++f)
    for (int os = 0; os <= 3; ++os)
      for (int h : kSteps)
        for (std::size_t l = 0; l < std::size(kLengths); ++l) {
          const auto id     = std::format("w{}_{}_{}_{}", f, os, h, l);
          const auto &node  = instance.getQuery(id);
          const int width   = std::abs(kLengths[l]);
          const int sourceO = instance.getQuery(node.lProgram.begin()->getStr_()).logicalOrigin;
          ASSERT_EQ(sourceO, os) << id;
          const auto row = std::ranges::find_if(
              kAgseOriginRows, [&](const AgseOriginRow &r) { return r.f == f && r.h == h && r.w == width && r.os == os; });
          ASSERT_NE(row, std::end(kAgseOriginRows)) << id;
          ASSERT_EQ(node.logicalOrigin, row->origin) << id;
          for (int n = 0; n < node.logicalOrigin + 8; ++n)
            ASSERT_EQ(node.logicalOrigin <= n, os * f + width - 1 <= n * h) << id << " n=" << n;
        }
}

namespace {

// Projekcja i redukcje krotek nad zrodlami o niezerowym poczatku i ogonie: okno win (poczatek 4,
// ogon 2) i przesuniety przeplot mix_sh1. Pary: wezel, jego zrodlo.
constexpr std::pair<const char *, const char *> kProjections[] = {
    {"win_copy", "win"},     {"win_expr", "win"},     {"win_min", "win"},     {"win_sum", "win"},
    {"mix_copy", "mix_sh1"}, {"mix_expr", "mix_sh1"}, {"mix_max", "mix_sh1"}, {"mix_avg", "mix_sh1"}};

void compileProjections(qTree &instance) {
  compilePlan(instance, R"(
        DECLARE x INTEGER, y INTEGER, z INTEGER STREAM wide, 1/10 TEXTFILE 'a.txt'
        DECLARE value INTEGER STREAM pa, 3/100 TEXTFILE 'a.txt'
        DECLARE value INTEGER STREAM pb, 1/20 TEXTFILE 'b.txt'
        SELECT * STREAM wide_sh1 FROM wide>1
        SELECT * STREAM win FROM wide_sh1@(1,2)
        SELECT * STREAM mix FROM pa#pb
        SELECT * STREAM mix_sh1 FROM mix>1
        SELECT * STREAM win_copy FROM win
        SELECT win[0]+win[1] STREAM win_expr FROM win
        SELECT * STREAM win_min FROM MIN(win)
        SELECT * STREAM win_sum FROM SUMC(win)
        SELECT * STREAM mix_copy FROM mix_sh1
        SELECT mix_sh1[0]*2 STREAM mix_expr FROM mix_sh1
        SELECT * STREAM mix_max FROM MAX(mix_sh1)
        SELECT * STREAM mix_avg FROM AVG(mix_sh1)
      )");
}

}  // namespace

// Projekcja i redukcje krotek przenosza poczatek zrodla bez zmian (projectionOrigin_eq).
TEST(ProofOracle, projectionOrigin_eq) {
  qTree instance;
  compileProjections(instance);
  ASSERT_FALSE(HasFatalFailure());
  for (const auto [id, source] : kProjections) {
    const auto &src = instance.getQuery(source);
    ASSERT_GT(src.logicalOrigin, 0) << source;
    ASSERT_EQ(instance.getQuery(id).logicalOrigin, src.logicalOrigin) << id;
  }
}

// Ogon projekcji i redukcji krotek to ogon zrodla, dokladna granica dostepnosci przy p = q = 1
// (projectionTail_exact).
TEST(ProofOracle, projectionTail_exact) {
  qTree instance;
  compileProjections(instance);
  ASSERT_FALSE(HasFatalFailure());
  for (const auto [id, source] : kProjections) {
    const auto &node = instance.getQuery(id);
    const int ws     = instance.getQuery(source).startupLatency;
    ASSERT_GT(ws, 0) << source;
    ASSERT_EQ(node.rInterval, instance.getQuery(source).rInterval) << id;
    ASSERT_EQ(node.startupLatency, ws) << id;
    ASSERT_TRUE(tailIsExact(1, 1, ws, node.startupLatency, [](int n) { return n; })) << id;
  }
}

namespace {

// Zrodla okien rekordowych: okno win (poczatek 4, ogon 2), przesuniety przeplot mix_sh1 oraz
// src przesuniety o 0..3 rekordow (poczatek 0..3, ogon 0), ktory trafia w kAgseOriginRows.
constexpr const char *kRecordWindowSources[] = {"win", "mix_sh1", "src", "src_sh1", "src_sh2", "src_sh3"};

// Najszersze okno wezla; obok niego w tej samej liscie SELECT stoja okna 1 i (N+1)/2.
constexpr int kRecordWindowWidths[] = {1, 2, 3, 5, 8};

std::string recordWindowId(const char *source, int width) { return std::format("rw_{}_{}", source, width); }

void compileRecordWindows(qTree &instance) {
  std::string text = R"(
        DECLARE x INTEGER, y INTEGER, z INTEGER STREAM wide, 1/10 TEXTFILE 'a.txt'
        DECLARE value INTEGER STREAM pa, 3/100 TEXTFILE 'a.txt'
        DECLARE value INTEGER STREAM pb, 1/20 TEXTFILE 'b.txt'
        DECLARE value INTEGER STREAM src, 1/10 TEXTFILE 'c.txt'
        SELECT * STREAM wide_sh1 FROM wide>1
        SELECT * STREAM win FROM wide_sh1@(1,2)
        SELECT * STREAM mix FROM pa#pb
        SELECT * STREAM mix_sh1 FROM mix>1
        SELECT * STREAM src_sh1 FROM src>1
        SELECT * STREAM src_sh2 FROM src>2
        SELECT * STREAM src_sh3 FROM src>3
)";
  for (const auto *source : kRecordWindowSources)
    for (int width : kRecordWindowWidths)
      text += std::format(
          "SELECT MIN({0}[0] : 1), SUMC({0}[0] * 2 : {1}), AVG({0}[0] : {2}), MAX({0}[0] + 1 : {1}) STREAM {3} FROM {0}\n",
          source, width, (width + 1) / 2, recordWindowId(source, width));
  compilePlan(instance, text);
}

}  // namespace

// Okno rekordowe MIN/MAX/AVG/SUMC(e : N) to AGSE z F = h = 1, w = N: O <= n dokladnie wtedy,
// gdy O_S + N - 1 <= n przy najszerszym N z listy SELECT (recordWindowOrigin_le_iff), i O jest
// wartoscia agseOrigin z tablicy Lean, gdy wiersz istnieje.
TEST(ProofOracle, recordWindowOrigin_le_iff) {
  qTree instance;
  compileRecordWindows(instance);
  ASSERT_FALSE(HasFatalFailure());
  for (const auto *source : kRecordWindowSources) {
    const int sourceO = instance.getQuery(source).logicalOrigin;
    for (int width : kRecordWindowWidths) {
      const auto id    = recordWindowId(source, width);
      const auto &node = instance.getQuery(id);
      for (int n = 0; n < node.logicalOrigin + 8; ++n)
        ASSERT_EQ(node.logicalOrigin <= n, sourceO + width - 1 <= n) << id << " n=" << n;
      const auto row = std::ranges::find_if(
          kAgseOriginRows, [&](const AgseOriginRow &r) { return r.f == 1 && r.h == 1 && r.w == width && r.os == sourceO; });
      if (row != std::end(kAgseOriginRows))
        ASSERT_EQ(node.logicalOrigin, row->origin) << id;
      else
        ASSERT_TRUE(width > 5 || sourceO > 3) << id << ": brak wiersza kAgseOriginRows w jego zakresie";
    }
  }
  ASSERT_GT(instance.getQuery("win").logicalOrigin, 0);
  ASSERT_GT(instance.getQuery("mix_sh1").logicalOrigin, 0);
}

// Ogon okna rekordowego to ogon zrodla, dokladna granica dostepnosci przy p = q = 1
// (recordWindowTail_exact); interwal zostaje interwalem zrodla.
TEST(ProofOracle, recordWindowTail_exact) {
  qTree instance;
  compileRecordWindows(instance);
  ASSERT_FALSE(HasFatalFailure());
  ASSERT_GT(instance.getQuery("win").startupLatency, 0);
  ASSERT_GT(instance.getQuery("mix_sh1").startupLatency, 0);
  for (const auto *source : kRecordWindowSources) {
    const auto &src = instance.getQuery(source);
    for (int width : kRecordWindowWidths) {
      const auto id    = recordWindowId(source, width);
      const auto &node = instance.getQuery(id);
      ASSERT_EQ(node.rInterval, src.rInterval) << id;
      ASSERT_EQ(node.startupLatency, src.startupLatency) << id;
      ASSERT_TRUE(tailIsExact(1, 1, src.startupLatency, node.startupLatency, [](int n) { return n; })) << id;
    }
  }
}

namespace {

// Plan ze wszystkimi wierszami Tabeli 1 (PlanInstances.lean) do osmiu poziomow, z niezerowymi
// poczatkami i ogonami: przesuniecie, przeplot, AGSE, projekcja, Theta, ~Theta, redukcja krotek,
// okno rekordowe, suma i roznica. Przeplot wymaga tych samych schematow, wiec jego strony sa
// wyrownane projekcja do jednego pola. Niepusty dir poprzedza nazwy plikow zrodel i jest katalogiem
// STORAGE wykonania.
std::string deepPlanText(const std::string &dir) {
  return (dir.empty() ? std::string() : std::format("STORAGE '{}'\n", dir)) + std::format(R"(
DECLARE v INTEGER STREAM pa, 2/10 TEXTFILE '{0}a.txt'
DECLARE v INTEGER STREAM pb, 3/10 TEXTFILE '{0}b.txt'
DECLARE x INTEGER, y INTEGER, z INTEGER STREAM pc, 1/10 TEXTFILE '{0}c.txt'
SELECT * STREAM b2 FROM pb>2
SELECT * STREAM h1 FROM pa#b2
SELECT * STREAM g1 FROM pc@(2,4)
SELECT * STREAM h1s FROM h1>1
SELECT h1[0]+1 STREAM p2 FROM h1
SELECT * STREAM t2 FROM h1&3/10
SELECT * STREAM m2 FROM h1%3/10
SELECT * STREAM r2 FROM MIN(g1)
SELECT MIN(g1[0] : 3), SUMC(g1[1] : 5) STREAM w2 FROM g1
SELECT * STREAM s3 FROM t2+h1s
SELECT * STREAM d3 FROM p2-3/10
SELECT w2[0]+w2[1] STREAM w3 FROM w2
SELECT * STREAM x3 FROM w3#m2
SELECT s3[0]+s3[1] STREAM s4 FROM s3
SELECT * STREAM y4 FROM s4#d3
SELECT * STREAM z4 FROM x3>2
SELECT * STREAM a5 FROM y4@(1,2)
SELECT MAX(y4[0] : 4) STREAM r5 FROM y4
SELECT * STREAM q5 FROM a5+z4
)",
                                                                                          dir);
}

// Odczyt w modelu PlanComposition.lean: wezel wejsciowy i indeks jego rekordu (ujemny nie istnieje).
struct PlanRead {
  std::string input;
  std::int64_t index;
};

// reads n (deps = false) albo deps n (deps = true) wezla q w postaci z PlanInstances.lean, z map
// silnika (dataModel::queryInputsAvailable). Rozni je tylko przeplot: czyta jeden rekord, a jego
// poczatek to wspolny prog obu wejsc (originReady).
std::vector<PlanRead> planReads(qTree &instance, const query &q, int n, bool deps) {
  const auto &op          = q.lProgram.back();
  const std::string first = q.lProgram.begin()->getStr_();
  const auto second       = [&] { return std::next(q.lProgram.begin()); };
  const auto deltaOf      = [&](const std::string &id) { return instance.getQuery(id).rInterval; };
  std::vector<PlanRead> reads;
  switch (op.getCommandID()) {
    case PUSH_STREAM: {
      // Projekcja czyta rekord n, okno rekordowe rekordy n-(N-1) ... n przy najszerszym N.
      int width = 1;
      for (const auto &group : q.windowGroups)
        width = std::max(width, group.width);
      for (int k = 0; k < width; ++k)
        reads.push_back({first, n - k});
    } break;
    case STREAM_TIMEMOVE:
      reads.push_back({first, n - std::get<int>(op.getVT())});
      break;
    case STREAM_SUM:
    case STREAM_AVG:
    case STREAM_MIN:
    case STREAM_MAX:
      reads.push_back({first, n});
      break;
    case STREAM_SUBTRACT:
      reads.push_back({first, Subtract(deltaOf(first), op.getRI(), n)});
      break;
    case STREAM_DEHASH_DIV:
      reads.push_back({first, Div(q.rInterval, second()->getRI(), n)});
      break;
    case STREAM_DEHASH_MOD:
      reads.push_back({first, Mod(second()->getRI(), q.rInterval, n)});
      break;
    case STREAM_ADD:
      reads.push_back({first, Add(q.rInterval, deltaOf(first), n)});
      reads.push_back({second()->getStr_(), Add(q.rInterval, deltaOf(second()->getStr_()), n)});
      break;
    case STREAM_AGSE: {
      const auto [step, length] = std::get<std::pair<int, int>>(op.getVT());
      const int fields          = instance.getQuery(first).descriptorStorage().flatElementCount();
      for (int k = 0; k < std::abs(length); ++k)
        reads.push_back({first, floorDiv(static_cast<std::int64_t>(n) * step - k, fields)});
    } break;
    case STREAM_HASH: {
      const std::string other = second()->getStr_();
      if (deps) {
        const auto [a, b] = ratioOf(deltaOf(first), deltaOf(other));
        reads.push_back({first, indexA(a, b, n)});
        reads.push_back({other, indexB(a, b, n)});
      } else {
        int position          = 0;
        const bool takeSecond = Hash(deltaOf(first), deltaOf(other), n, position);
        reads.push_back({takeSecond ? other : first, position});
      }
    } break;
    default:
      ADD_FAILURE() << q.id << ": operator spoza Tabeli 1";
  }
  return reads;
}

// Rekord n wezla q jest okreslony, gdy kazdy rekord z deps lezy w okreslonej czesci wejscia
// (OriginRule). Wejscie bez policzonego poczatku znaczy, ze plan nie jest topologiczny.
bool depsDefined(qTree &instance, const query &q, const std::map<std::string, int> &origin, int n) {
  return std::ranges::all_of(planReads(instance, q, n, true), [&](const PlanRead &read) {
    const auto it = origin.find(read.input);
    if (it == origin.end()) ADD_FAILURE() << q.id << " czyta " << read.input << ", ktory stoi dalej w planie";
    return it != origin.end() && read.index >= it->second;
  });
}

// Liczba rekordow, na ktorej powtarza sie warunek gotowosci kazdego wezla planow ponizej.
constexpr int kPlanSpan = 240;

// Poczatki z samych deps i poczatkow zrodel, wezel po wezle w kolejnosci planu.
std::map<std::string, int> modelOrigins(qTree &instance) {
  std::map<std::string, int> origin;
  for (const auto &q : instance) {
    int o = q.logicalOrigin;
    if (!q.isDeclaration())
      for (o = 0; o < kPlanSpan && !depsDefined(instance, q, origin, o); ++o) {}
    origin[q.id] = o;
  }
  return origin;
}

// Najmniejsze ogony spelniajace localOK przy ogonach wejsc z tego samego przypisania: rekord n
// czytajacy rekord j wejscia i wymaga (n+1+w)*Delta >= (j+1+W_i)*Delta_i.
std::map<std::string, int> modelTails(qTree &instance, const std::map<std::string, int> &origin) {
  std::map<std::string, int> tail;
  for (const auto &q : instance) {
    int w = q.startupLatency;
    if (!q.isDeclaration()) {
      w = 0;
      for (int n = origin.at(q.id); n < origin.at(q.id) + kPlanSpan; ++n)
        for (const auto &read : planReads(instance, q, n, false)) {
          const auto ready = rational<int>(static_cast<int>(read.index) + 1 + tail.at(read.input)) *
                             instance.getQuery(read.input).rInterval / q.rInterval;
          const auto slots = -floorDiv(-ready.numerator(), ready.denominator());
          w                = std::max(w, static_cast<int>(slots) - n - 1);
        }
    }
    tail[q.id] = w;
  }
  return tail;
}

void compileDeepPlan(qTree &instance, const std::string &dir) {
  compilePlan(instance, deepPlanText(dir));
  if (::testing::Test::HasFatalFailure()) return;
  // Plan obejmuje kazdy wiersz Tabeli 1, takze okno rekordowe w liscie SELECT.
  std::set<command_id> operators;
  bool window = false;
  for (const auto &q : instance)
    if (!q.isDeclaration()) {
      operators.insert(q.lProgram.back().getCommandID());
      window = window || !q.windowGroups.empty();
    }
  for (const auto cmd : {PUSH_STREAM, STREAM_TIMEMOVE, STREAM_HASH, STREAM_DEHASH_DIV, STREAM_DEHASH_MOD, STREAM_ADD,
                         STREAM_SUBTRACT, STREAM_AGSE, STREAM_MIN})
    ASSERT_TRUE(operators.contains(cmd)) << static_cast<int>(cmd);
  ASSERT_TRUE(window);
}

}  // namespace

// Poczatki skompilowanego planu to poczatki wyznaczone z deps od zrodel w gore, a rekord n jest
// okreslony dokladnie od poczatku (plan_defined_iff_origin, *_originRule).
TEST(ProofOracle, plan_defined_iff_origin) {
  qTree instance;
  compileDeepPlan(instance, "");
  ASSERT_FALSE(HasFatalFailure());
  const auto origin = modelOrigins(instance);
  int shifted       = 0;
  for (const auto &q : instance) {
    if (q.isDeclaration()) continue;
    ASSERT_EQ(origin.at(q.id), q.logicalOrigin) << q.id;
    shifted += q.logicalOrigin > 0;
    for (int n = 0; n < q.logicalOrigin + kPlanSpan; ++n)
      ASSERT_EQ(q.logicalOrigin <= n, depsDefined(instance, q, origin, n)) << q.id << " n=" << n;
  }
  EXPECT_GE(shifted, 15);
}

// Ogony skompilowanego planu to najmniejsze dopuszczalne ogony zlozone od zrodel w gore: kazdy
// odczyt okreslonego rekordu trafia w rekord okreslony i zapisany, a ogon krotszy o 1 nie wystarcza
// w zadnym wezle (plan_rules_least, plan_rules_unique, *_leastTail).
TEST(ProofOracle, plan_rules_least) {
  qTree instance;
  compileDeepPlan(instance, "");
  ASSERT_FALSE(HasFatalFailure());
  const auto origin = modelOrigins(instance);
  const auto tail   = modelTails(instance, origin);
  int inherited     = 0;
  for (const auto &q : instance) {
    if (q.isDeclaration()) continue;
    ASSERT_EQ(tail.at(q.id), q.startupLatency) << q.id;
    bool tailedInput = false;
    for (int n = q.logicalOrigin; n < q.logicalOrigin + kPlanSpan; ++n)
      for (const auto &read : planReads(instance, q, n, false)) {
        ASSERT_GE(read.index, instance.getQuery(read.input).logicalOrigin) << q.id << " n=" << n;
        tailedInput = tailedInput || instance.getQuery(read.input).startupLatency > 0;
      }
    inherited += tailedInput;
  }
  // Zlozenie jest sprawdzane na wezlach, ktorych wejscia same maja ogon.
  EXPECT_GE(inherited, 12);
}

// Silnik wydaje rekord n wezla dokladnie w chwili (n+1+W)*Delta, kolejno od poczatku, i zaden
// odczyt nie chybia: to model wykonania z PlanComposition.lean (emitTime, plan_rules_feasible).
TEST(ProofOracle, plan_emission_schedule) {
  std::filesystem::remove_all(kExecDir);
  std::filesystem::create_directories(kExecDir);
  for (const char *name : {"a.txt", "b.txt"}) {
    std::ofstream data(std::filesystem::path(kExecDir) / name);
    for (int n = 0; n < 400; ++n)
      data << 1000 + n << '\n';
  }
  {
    std::ofstream data(std::filesystem::path(kExecDir) / "c.txt");
    for (int n = 0; n < 400; ++n)
      data << n << ' ' << n + 1 << ' ' << n + 2 << '\n';
  }
  qTree instance;
  compileDeepPlan(instance, std::string(kExecDir) + "/");
  ASSERT_FALSE(HasFatalFailure());

  // Horyzont, w ktorym kazdy wezel wydaje co najmniej cztery rekordy.
  rational<int> horizon(0);
  for (const auto &q : instance)
    horizon = std::max(horizon, rational<int>(q.logicalOrigin + q.startupLatency + 4) * q.rInterval);
  const auto trace = runPlan(instance, horizon);
  ASSERT_FALSE(HasFatalFailure());
  std::filesystem::remove_all(kExecDir);

  for (const auto &q : instance) {
    if (q.isDeclaration()) continue;
    ASSERT_TRUE(trace.contains(q.id)) << q.id;
    const auto &records = trace.at(q.id);
    int expected        = q.logicalOrigin;
    for (const auto &[n, record] : records) {
      ASSERT_EQ(n, expected++) << q.id;
      ASSERT_EQ(record.time, rational<int>(n + 1 + q.startupLatency) * q.rInterval) << q.id << " n=" << n;
    }
    const auto last = rational_cast<int>(horizon / q.rInterval) - 1 - q.startupLatency;
    ASSERT_EQ(expected - 1, last) << q.id;
    ASSERT_GE(records.size(), 4U) << q.id;
  }
}

namespace {

// Strony R1 (ma>2)#(mb>1) i (ma#mb)>3 maja ten sam interwal i poczatek, prawa krotszy ogon (2 i 0,
// jak w tail_can_be_strict), a za kazda stoi ten sam lancuch operatorow lhs<x> i rhs<x>.
constexpr const char *kR1Chain[] = {"", "_p", "_s", "_q", "_h", "_t", "_g", "_w", "_d", "_m"};

std::string r1ChainText(const std::string &dir) {
  std::string text = (dir.empty() ? std::string() : std::format("STORAGE '{}'\n", dir)) +
                     std::format(R"(DECLARE v INTEGER STREAM ma, 1/10 TEXTFILE '{0}a.txt'
DECLARE v INTEGER STREAM mb, 2/10 TEXTFILE '{0}b.txt'
DECLARE v INTEGER STREAM mx, 3/10 TEXTFILE '{0}c.txt'
SELECT * STREAM sa FROM ma>2
SELECT * STREAM sb FROM mb>1
SELECT * STREAM lhs FROM sa#sb
SELECT * STREAM ab FROM ma#mb
SELECT * STREAM rhs FROM ab>3
)",
                                 dir);
  for (const char *side : {"lhs", "rhs"})
    text += std::format(
        "SELECT {0}[0]*2 STREAM {0}_p FROM {0}\n"
        "SELECT * STREAM {0}_s FROM {0}_p+mx\n"
        "SELECT {0}_s[0]+{0}_s[1] STREAM {0}_q FROM {0}_s\n"
        "SELECT * STREAM {0}_h FROM {0}_q#mx\n"
        "SELECT * STREAM {0}_t FROM {0}_h&3/10\n"
        "SELECT * STREAM {0}_g FROM {0}_h@(1,3)\n"
        "SELECT SUMC({0}_g[0] : 4) STREAM {0}_w FROM {0}_g\n"
        "SELECT * STREAM {0}_d FROM {0}_w-1/2\n"
        "SELECT * STREAM {0}_m FROM {0}_t>1\n",
        side);
  return text;
}

}  // namespace

// Przepisanie R1 nie wydluza ogona zadnego wezla dalej w planie (plan_tail_mono).
TEST(ProofOracle, plan_tail_mono) {
  qTree instance;
  compilePlan(instance, r1ChainText(""));
  ASSERT_FALSE(HasFatalFailure());

  ASSERT_LT(instance.getQuery("rhs").startupLatency, instance.getQuery("lhs").startupLatency);
  for (const char *suffix : kR1Chain) {
    const auto &lhs = instance.getQuery(std::string("lhs") + suffix);
    const auto &rhs = instance.getQuery(std::string("rhs") + suffix);
    ASSERT_EQ(rhs.rInterval, lhs.rInterval) << suffix;
    ASSERT_EQ(rhs.logicalOrigin, lhs.logicalOrigin) << suffix;
    ASSERT_LE(rhs.startupLatency, lhs.startupLatency) << suffix;
  }
}

// R1 jest dopuszczalne na kazdym wezle dalej w planie (r1_plan_admissible, plan_substitution).
// Ten sam plan wykonany slot po slocie: kazda para lhs<x> i rhs<x> ma te same rekordy pod tymi
// samymi indeksami logicznymi od poczatku, a prawa wydaje kazdy z nich nie pozniej.
TEST(ProofOracle, r1_plan_admissible) {
  std::filesystem::remove_all(kExecDir);
  std::filesystem::create_directories(kExecDir);
  for (const auto [name, base] : {std::pair{"a.txt", 1000}, std::pair{"b.txt", 2000}, std::pair{"c.txt", 3000}}) {
    std::ofstream data(std::filesystem::path(kExecDir) / name);
    for (int n = 0; n < 900; ++n)
      data << base + n << '\n';
  }
  qTree instance;
  compilePlan(instance, r1ChainText(std::string(kExecDir) + "/"));
  ASSERT_FALSE(HasFatalFailure());

  // Horyzont, w ktorym kazdy wezel wydaje co najmniej dziesiec rekordow.
  rational<int> horizon(0);
  for (const auto &q : instance)
    horizon = std::max(horizon, rational<int>(q.logicalOrigin + q.startupLatency + 10) * q.rInterval);
  const auto trace = runPlan(instance, horizon);
  ASSERT_FALSE(HasFatalFailure());
  std::filesystem::remove_all(kExecDir);

  for (const char *suffix : kR1Chain) {
    const std::string lhsId = std::string("lhs") + suffix;
    const std::string rhsId = std::string("rhs") + suffix;
    const auto &lhsQry      = instance.getQuery(lhsId);
    const auto &rhsQry      = instance.getQuery(rhsId);
    ASSERT_EQ(rhsQry.rInterval, lhsQry.rInterval) << suffix;
    ASSERT_EQ(rhsQry.logicalOrigin, lhsQry.logicalOrigin) << suffix;
    ASSERT_LE(rhsQry.startupLatency, lhsQry.startupLatency) << suffix;

    ASSERT_TRUE(trace.contains(lhsId)) << suffix;
    ASSERT_TRUE(trace.contains(rhsId)) << suffix;
    const auto &lhs = trace.at(lhsId);
    const auto &rhs = trace.at(rhsId);
    ASSERT_GE(lhs.size(), 10U) << suffix;
    ASSERT_EQ(lhs.begin()->first, lhsQry.logicalOrigin) << suffix;
    ASSERT_EQ(rhs.begin()->first, rhsQry.logicalOrigin) << suffix;
    // Rozne wartosci w sladzie wykluczaja porownanie samych wartosci zastepczych NULL.
    std::set<rdb::descFldVT> distinct;
    for (const auto &[n, record] : lhs) {
      ASSERT_TRUE(rhs.contains(n)) << suffix << " n=" << n;
      ASSERT_FALSE(std::holds_alternative<std::monostate>(record.field)) << suffix << " n=" << n;
      ASSERT_TRUE(record.field == rhs.at(n).field) << suffix << " n=" << n;
      ASSERT_LE(rhs.at(n).time, record.time) << suffix << " n=" << n;
      distinct.insert(record.field);
    }
    ASSERT_GE(distinct.size(), 2U) << suffix;
  }
}

namespace {

// Profs/VarTail.lean. Obie strony R1 podajemy jawnie, bo przy VAR dziala straznik #626.
// Krok siatki to 1/30 s. Zegar liczy co dwa kroki, a seen odczytuje stan w kazdym.
// W drugiej probie przesuniecie o dwa rekordy wyrownuje chwile odczytu i zapisu.
// Pozniejsza regula na mb zeruje licznik co szesc krokow, takze przy zbiegu z advance.
void runVarPlan(const char *expression, bool aligned, Trace &trace) {
  std::filesystem::remove_all(kExecDir);
  std::filesystem::create_directories(kExecDir);
  for (const auto [name, base] : {std::pair{"a.txt", 1000}, std::pair{"b.txt", 2000}}) {
    std::ofstream data(std::filesystem::path(kExecDir) / name);
    for (int n = 0; n < 80; ++n)
      data << base + n << '\n';
  }
  auto plan = std::format(R"(STORAGE '{0}'
DECLARE v INTEGER STREAM ma, 1/10 TEXTFILE '{0}a.txt'
DECLARE v INTEGER STREAM mb, 1/5 TEXTFILE '{0}b.txt'
DECLARE v INTEGER STREAM clk, 1/15 TEXTFILE '{0}a.txt'
DECLARE v INTEGER STREAM fast, 1/30 TEXTFILE '{0}a.txt'
VAR ticks = 0
VAR hits = 0
SELECT * STREAM ticker FROM clk
RULE tick ON ticker WHEN 1 = 1 DO SET ?ticks = ?ticks + 1
SELECT * STREAM merged FROM {1}
SELECT * STREAM base FROM merged{2}
SELECT ?ticks STREAM observed FROM base
SELECT ?hits STREAM feedback FROM base
RULE advance ON feedback WHEN 1 = 1 DO SET ?hits = feedback[0] + 1
SELECT ?hits STREAM seen FROM fast
)",
                          std::string(kExecDir) + "/", expression, aligned ? ">2" : "");
  if (aligned) plan += "SELECT * STREAM slow FROM mb\nRULE clear ON slow WHEN 1 = 1 DO SET ?hits = 0\n";

  qTree instance;
  ASSERT_NO_FATAL_FAILURE(compilePlan(instance, plan));
  trace = runPlan(instance, rational<int>(2));
  std::filesystem::remove_all(kExecDir);
  for (const char *id : {"merged", "base", "observed", "feedback", "seen"})
    ASSERT_TRUE(trace.contains(id)) << id;
}

}  // namespace

// Pierwszy rekord obu stron ma indeks 3. Zmiana ogona z 2 na 0 przesuwa odczyt ticks
// i pierwsza aktualizacje hits. Zapis z chwili t widac na fast dopiero w chwili t + 1/30.
TEST(ProofOracle, firstMay_iff) {
  Trace lhs, rhs;
  ASSERT_NO_FATAL_FAILURE(runVarPlan("(ma>2)#(mb>1)", false, lhs));
  ASSERT_NO_FATAL_FAILURE(runVarPlan("(ma#mb)>3", false, rhs));
  for (const auto &[trace, tail] : {std::pair{&lhs, 2}, std::pair{&rhs, 0}}) {
    SCOPED_TRACE(tail);
    const auto &observed = trace->at("observed");
    const auto &seen     = trace->at("seen");
    ASSERT_EQ(observed.size(), static_cast<size_t>(30 - 3 - tail));
    ASSERT_EQ(trace->at("base").size(), observed.size());
    ASSERT_EQ(seen.size(), 60U);
    for (int n = 3; n < 30 - tail; ++n) {
      ASSERT_TRUE(observed.contains(n));
      ASSERT_TRUE(trace->at("base").contains(n));
      EXPECT_EQ(trace->at("base").at(n).time, observed.at(n).time);
      EXPECT_EQ(observed.at(n).time, rational<int>(n + 1 + tail, 15));
      EXPECT_EQ(observed.at(n).value, n + tail);
    }
    for (int k = 0; k < 60; ++k) {
      ASSERT_TRUE(seen.contains(k));
      EXPECT_EQ(seen.at(k).value, std::max(0, k / 2 - 3 - tail)) << k;
    }
  }
  for (const auto &[n, record] : lhs.at("base")) {
    ASSERT_TRUE(rhs.at("base").contains(n));
    EXPECT_EQ(record.value, rhs.at("base").at(n).value) << n;
  }
}

// Wspolny harmonogram na granicy ze stanem. Sprawdzamy tez niezalezna rekurencje,
// aby dwie identycznie bledne realizacje zapisu nie wystarczyly do zaliczenia testu.
TEST(ProofOracle, stateful_substitution) {
  Trace lhs, rhs;
  ASSERT_NO_FATAL_FAILURE(runVarPlan("(ma>2)#(mb>1)", true, lhs));
  ASSERT_NO_FATAL_FAILURE(runVarPlan("(ma#mb)>3", true, rhs));
  ASSERT_EQ(lhs.at("merged").begin()->second.time, rational<int>(6, 15));
  ASSERT_EQ(rhs.at("merged").begin()->second.time, rational<int>(4, 15));
  for (const char *id : {"base", "observed", "feedback", "seen"}) {
    SCOPED_TRACE(id);
    const auto &left  = lhs.at(id);
    const auto &right = rhs.at(id);
    ASSERT_EQ(left.size(), right.size());
    for (const auto &[n, record] : left) {
      ASSERT_TRUE(right.contains(n));
      EXPECT_EQ(record.time, right.at(n).time) << n;
      EXPECT_EQ(record.value, right.at(n).value) << n;
    }
  }
  ASSERT_EQ(lhs.at("seen").size(), 60U);
  for (const char *id : {"base", "observed", "feedback"})
    ASSERT_EQ(lhs.at(id).size(), 25U) << id;
  int hits = 0;
  for (int step = 1; step <= 60; ++step) {
    ASSERT_TRUE(lhs.at("seen").contains(step - 1));
    EXPECT_EQ(lhs.at("seen").at(step - 1).value, hits) << step;
    if (step >= 12 && step % 2 == 0) {
      const int n = step / 2 - 1;
      for (const char *id : {"base", "observed", "feedback"}) {
        ASSERT_TRUE(lhs.at(id).contains(n));
        EXPECT_EQ(lhs.at(id).at(n).time, rational<int>(step, 30)) << id;
      }
      EXPECT_EQ(lhs.at("observed").at(n).value, n);
      EXPECT_EQ(lhs.at("feedback").at(n).value, hits);
      ++hits;
    }
    if (step % 6 == 0) hits = 0;
  }
}

namespace {

// Timing z Profs/VarTail.lean: poczatek o i ogon w w slotach wezla, okres d w jednostkach siatki.
// Odejmowanie w count jest odejmowaniem w N.
struct VarTiming {
  int o, w, d;
  int slot(int n) const { return (n + 1 + w) * d - 1; }
  int count(int k) const { return std::max(0, k / d - (o + w)); }
  bool due(int k) const { return count(k) < count(k + 1); }
  int firstMay(const VarTiming &writer) const { return std::max(o, (writer.o + 1 + writer.w) * writer.d / d - w); }
};

}  // namespace

// Duzy stosunek okresow: state czyta ?c co 1 s, a hourtick zeruje ?c co 3600 s. Krok siatki to 1 s.
// Zapis z chwili 3600 s jest w tym samym kroku jeszcze niewidoczny, wiec zerowanie widzi dopiero
// rekord firstMay = 3600 w chwili 3601 s. W kroku 3600 s przyrost cnt i zerowanie clear trafiaja
// w ten sam slot i wygrywa pozniejsza w tekscie clear (D3).
TEST(ProofOracle, firstMay_count) {
  constexpr int kHour  = 3600;
  constexpr int kReads = kHour + 4;
  std::filesystem::remove_all(kExecDir);
  std::filesystem::create_directories(kExecDir);
  {
    std::ofstream fast(std::filesystem::path(kExecDir) / "fast.txt");
    for (int n = 0; n < kReads + 2; ++n)
      fast << n + 1 << '\n';
    std::ofstream slow(std::filesystem::path(kExecDir) / "slow.txt");
    for (int n = 0; n < 3; ++n)
      slow << n + 1 << '\n';
  }
  const auto plan = std::format(R"(STORAGE '{0}'
DECLARE v INTEGER STREAM fast, 1 TEXTFILE '{0}fast.txt'
DECLARE v INTEGER STREAM slow, {1} TEXTFILE '{0}slow.txt'
VAR c = 0
SELECT ?c STREAM state FROM fast
RULE cnt ON state WHEN 1 = 1 DO SET ?c = ?c + 1
SELECT * STREAM hourtick FROM slow
RULE clear ON hourtick WHEN 1 = 1 DO SET ?c = 0
)",
                                std::string(kExecDir) + "/", kHour);

  qTree instance;
  ASSERT_NO_FATAL_FAILURE(compilePlan(instance, plan));
  const Trace trace = runPlan(instance, rational<int>(kReads));
  std::filesystem::remove_all(kExecDir);
  ASSERT_TRUE(trace.contains("state"));
  ASSERT_TRUE(trace.contains("hourtick"));

  const VarTiming reader{0, 0, 1};
  const VarTiming writer{0, 0, kHour};
  ASSERT_EQ(trace.at("hourtick").size(), 1U);
  ASSERT_TRUE(trace.at("hourtick").contains(0));
  EXPECT_EQ(trace.at("hourtick").at(0).time, rational<int>(writer.slot(0) + 1));
  ASSERT_EQ(reader.firstMay(writer), kHour);

  const auto &state = trace.at("state");
  ASSERT_EQ(state.size(), static_cast<size_t>(kReads));
  int c = 0;
  for (int n = 0; n < kReads; ++n) {
    SCOPED_TRACE(n);
    ASSERT_TRUE(state.contains(n));
    const int k = reader.slot(n);
    EXPECT_EQ(state.at(n).time, rational<int>(k + 1));
    EXPECT_EQ(state.at(n).value, c);
    // firstMay_count: rekord n moze widziec zerowanie wtedy i tylko wtedy, gdy przed jego krokiem
    // byla emisja hourtick. Tu zerowanie zawsze wpisuje 0, wiec widac to po odejsciu od c = n.
    const bool may = reader.firstMay(writer) <= n;
    EXPECT_EQ(may, writer.count(k) > 0);
    EXPECT_EQ(may, state.at(n).value != n);
    // Krok k: cnt (wczesniej w tekscie) proponuje c + 1, clear (pozniej) proponuje 0.
    c = writer.due(k) ? 0 : c + 1;
  }
  EXPECT_EQ(state.at(kHour - 1).value, kHour - 1);
  EXPECT_EQ(state.at(kHour).value, 0);
}

namespace {

// Odczyty ?X w strumieniach up i down z ProofOracle.commit_order, slot po slocie. v[k] to rekord src
// z kroku k. W slocie najpierw liczy sie up, a po nim down (FROM up). Regula r_up stoi na up, a r_down
// na down. W tekscie r_down jest przed r_up, a w kolejnosci wykonania po niej. Poprawna semantyka:
// oba odczyty widza stan sprzed slotu (D1), a przy zbiegu wygrywa pozniejsza w tekscie r_up (D3).
// Flaga immediate daje down widocznosc zapisu r_up z tego samego slotu. Flaga lastExecutedWins
// oddaje zbieg r_down jako regule wykonanej ostatnio.
std::pair<std::vector<int>, std::vector<int>> conflictReads(const std::vector<int> &v, bool immediate, bool lastExecutedWins) {
  std::vector<int> up, down;
  int x = 0;
  for (const int value : v) {
    up.push_back(x);
    const std::optional<int> upWrite = value > 0 ? std::optional(value) : std::nullopt;
    down.push_back(immediate && upWrite ? *upWrite : x);
    const int downWrite = down.back() + 1;  // r_down odpala w kazdym slocie
    x                   = upWrite && !lastExecutedWins ? *upWrite : downWrite;
  }
  return {up, down};
}

}  // namespace

// Kolejnosc konfliktu (D3) a kolejnosc wykonania wezlow. Pozniejsza w tekscie r_up stoi na up,
// liczonym w slocie wczesniej, a r_down na down, liczonym pozniej. Co czwarty rekord src jest
// dodatni i wtedy obie reguly pisza ?X w tym samym slocie. Przy natychmiastowej widocznosci zapisu
// down widzialby wartosc r_up z biezacego slotu. Gdyby wygrywala regula wykonana ostatnio, ?X
// roslby o 1 w kazdym slocie. Obie bledne semantyki daja inny slad niz silnik.
TEST(ProofOracle, commit_order) {
  constexpr int kRecords = 40;
  std::vector<int> v;
  for (int n = 0; n < kRecords; ++n)
    v.push_back(n % 4 == 3 ? 50 + n : -(n % 3));
  std::filesystem::remove_all(kExecDir);
  std::filesystem::create_directories(kExecDir);
  {
    std::ofstream src(std::filesystem::path(kExecDir) / "src.txt");
    for (const int value : v)
      src << value << '\n';
    src << 0 << '\n';
  }
  const auto plan = std::format(R"(STORAGE '{0}'
DECLARE v INTEGER STREAM src, 1 TEXTFILE '{0}src.txt'
VAR X = 0
SELECT ?X, src[0] STREAM up FROM src
SELECT ?X STREAM down FROM up
RULE r_down ON down WHEN 1 = 1 DO SET ?X = down[0] + 1
RULE r_up ON up WHEN up[1] > 0 DO SET ?X = up[1]
)",
                                std::string(kExecDir) + "/");

  qTree instance;
  ASSERT_NO_FATAL_FAILURE(compilePlan(instance, plan));
  const Trace trace = runPlan(instance, rational<int>(kRecords));
  std::filesystem::remove_all(kExecDir);

  std::pair<std::vector<int>, std::vector<int>> engine;
  for (const auto &[id, reads] : {std::pair{"up", &engine.first}, std::pair{"down", &engine.second}}) {
    SCOPED_TRACE(id);
    ASSERT_TRUE(trace.contains(id));
    const auto &records = trace.at(id);
    ASSERT_EQ(records.size(), static_cast<size_t>(kRecords));
    for (int n = 0; n < kRecords; ++n) {
      ASSERT_TRUE(records.contains(n)) << n;
      EXPECT_EQ(records.at(n).time, rational<int>(n + 1)) << n;
      reads->push_back(records.at(n).value);
    }
  }

  const auto expected = conflictReads(v, false, false);
  for (int n = 0; n < kRecords; ++n) {
    EXPECT_EQ(engine.first[n], expected.first[n]) << "up n=" << n;
    EXPECT_EQ(engine.second[n], expected.second[n]) << "down n=" << n;
  }
  EXPECT_NE(conflictReads(v, true, false), engine) << "natychmiastowa widocznosc zapisu";
  EXPECT_NE(conflictReads(v, false, true), engine) << "wygrywa regula wykonana ostatnio";
}

namespace {

// Wyrazenia FROM dajace trojki (o, w, d) z varTimings w OracleMain.lean, krok siatki 1 s. Przesuniecie
// >k daje poczatek k i zeruje ogon, a suma ze zrodlem o dluzszym okresie daje ogon. Wszystkie trojki
// siatki sa osiagalne, wiec zaden wiersz kVarTimingRows nie jest pominiety. Kompilator sprawdza ponizej,
// ze wezel ma dokladnie trojke z tablicy.
struct VarTimingPlan {
  int o, w, d;
  const char *from;
};

constexpr VarTimingPlan kVarTimingPlans[] = {
    {0, 0, 1, "a"},        {0, 0, 2, "b2"},        {0, 0, 3, "b3"},        {2, 0, 1, "a>2"},
    {1, 0, 2, "b2>1"},     {0, 2, 1, "a+b3"},      {0, 1, 2, "b2+b3"},     {1, 1, 1, "(a>1)+b2"},
    {2, 2, 1, "(a>2)+b3"}, {1, 2, 2, "(b2>1)+b5"}, {2, 1, 3, "(b3>2)+b5"}, {0, 1, 3, "b3+b5"},
};

int varTimingPlan(int o, int w, int d) {
  for (int i = 0; const auto &plan : kVarTimingPlans) {
    if (plan.o == o && plan.w == w && plan.d == d) return i;
    ++i;
  }
  return -1;
}

}  // namespace

// Tablice Timing.slot, count, firstMay i due z Profs/VarTail.lean (OracleMain.lean). Jeden plan zawiera
// piszacego w<i> z regula SET ?Y<i> = ?Y<i> + 1 dla kazdej trojki oraz czytelnika r<i>_<j> zmiennej ?Y<i>
// dla kazdej pary. Rekord n czytelnika powstaje w chwili slot + 1 i widzi count zapisow, czyli emisje
// piszacego scisle przed swoim krokiem (D1). Pierwszy rekord z niezerowa wartoscia ma indeks firstMay.
// Emisje piszacego w krokach 0..47 sa dokladnie wartosciami due.
TEST(ProofOracle, var_timing_table) {
  constexpr int kPlans   = static_cast<int>(std::size(kVarTimingPlans));
  constexpr int kHorizon = 48;
  // Plan ma 162 strumienie po ok. 2 deskryptory, a miekki limit na macOS to 256. xretractor podnosi go
  // przy starcie, test tworzy dataModel wprost.
  ASSERT_EQ(proclimits::raiseOpenFilesLimit().err, 0);
  std::filesystem::remove_all(kExecDir);
  std::filesystem::create_directories(kExecDir);
  {
    std::ofstream src(std::filesystem::path(kExecDir) / "src.txt");
    for (int n = 0; n < 2 * kHorizon; ++n)
      src << n + 1 << '\n';
  }
  std::string plan = std::format(
      "STORAGE '{0}/'\n"
      "DECLARE v INTEGER STREAM a, 1 TEXTFILE '{0}/src.txt'\n"
      "DECLARE v INTEGER STREAM b2, 2 TEXTFILE '{0}/src.txt'\n"
      "DECLARE v INTEGER STREAM b3, 3 TEXTFILE '{0}/src.txt'\n"
      "DECLARE v INTEGER STREAM b5, 5 TEXTFILE '{0}/src.txt'\n",
      kExecDir);
  for (int i = 0; i < kPlans; ++i)
    plan += std::format("VAR Y{0} = 0\nSELECT * STREAM w{0} FROM {1}\nRULE inc{0} ON w{0} WHEN 1 = 1 DO SET ?Y{0} = ?Y{0} + 1\n",
                        i, kVarTimingPlans[i].from);
  for (int i = 0; i < kPlans; ++i)
    for (int j = 0; j < kPlans; ++j)
      plan += std::format("SELECT ?Y{0} STREAM r{0}_{1} FROM {2}\n", i, j, kVarTimingPlans[j].from);

  qTree instance;
  ASSERT_NO_FATAL_FAILURE(compilePlan(instance, plan));
  auto expectTiming = [&](const std::string &id, const VarTimingPlan &want) {
    const auto &q = instance.getQuery(id);
    EXPECT_EQ(q.logicalOrigin, want.o) << id;
    EXPECT_EQ(q.startupLatency, want.w) << id;
    EXPECT_EQ(q.rInterval, rational<int>(want.d)) << id;
  };
  for (int i = 0; i < kPlans; ++i) {
    expectTiming(std::format("w{}", i), kVarTimingPlans[i]);
    for (int j = 0; j < kPlans; ++j)
      expectTiming(std::format("r{}_{}", i, j), kVarTimingPlans[j]);
  }
  ASSERT_FALSE(HasFailure());
  const Trace trace = runPlan(instance, rational<int>(kHorizon));
  std::filesystem::remove_all(kExecDir);

  std::set<std::pair<int, int>> pairs;
  for (const auto &row : kVarTimingRows) {
    const int i = varTimingPlan(row.wo, row.ww, row.wd);
    const int j = varTimingPlan(row.ro, row.rw, row.rd);
    ASSERT_GE(i, 0) << "brak planu dla piszacego " << row.wo << "," << row.ww << "," << row.wd;
    ASSERT_GE(j, 0) << "brak planu dla czytelnika " << row.ro << "," << row.rw << "," << row.rd;
    pairs.emplace(i, j);
    const std::string id = std::format("r{}_{}", i, j);
    SCOPED_TRACE(std::format("{} n={}", id, row.n));
    ASSERT_TRUE(trace.contains(id));
    ASSERT_TRUE(trace.at(id).contains(row.n));
    const auto &record = trace.at(id).at(row.n);
    EXPECT_EQ(record.time, rational<int>(row.slot + 1));
    EXPECT_EQ(record.value, row.count);
    // firstMay_count: prog firstMay to pierwszy rekord, ktory widzi zapis piszacego.
    EXPECT_EQ(row.firstMay <= row.n, row.count > 0);
  }
  EXPECT_EQ(pairs.size(), static_cast<size_t>(kPlans * kPlans));

  std::vector<std::map<int, rational<int>>> due(kPlans);
  for (const auto &row : kVarDueRows) {
    const int i = varTimingPlan(row.o, row.w, row.d);
    ASSERT_GE(i, 0) << row.o << "," << row.w << "," << row.d;
    if (row.due >= 0) due[i][row.due] = rational<int>(row.k + 1);
  }
  for (int i = 0; i < kPlans; ++i) {
    const std::string id = std::format("w{}", i);
    SCOPED_TRACE(id);
    ASSERT_TRUE(trace.contains(id));
    ASSERT_FALSE(due[i].empty());
    ASSERT_EQ(trace.at(id).size(), due[i].size());
    for (const auto &[n, at] : due[i]) {
      ASSERT_TRUE(trace.at(id).contains(n)) << n;
      EXPECT_EQ(trace.at(id).at(n).time, at) << n;
    }
  }
}

// ===== Przepisania funkcji SOperations.hpp (Profs/EngineRules.lean, #634, krok A4) =====
//
// Twierdzenia <nazwa>Cpp_* mowia o przepisaniu funkcji C++ do Lean w arytmetyce sprawdzanej.
// Tablice kCpp* sa liczone tymi przepisaniami (OracleMain.lean), a testy ponizej porownuja je
// z funkcjami C++ na siatce malych wartosci i punktow przy INT_MAX, INT64_MAX i granicy __int128.
// Zgodnosc na siatce przenosi twierdzenia z przepisania na kod; wiernosc poza siatka sprawdza
// czlowiek. Wiersz z defined = false to punkt, w ktorym przepisanie daje none (UB w C++):
// funkcji C++ sie tam nie wola, a test sprawdza, ze punkt lezy dokladnie poza kontraktem.

namespace {

constexpr std::int64_t kInt64Min = std::numeric_limits<std::int64_t>::min();
constexpr __int128 kInt128Max    = (((__int128{1} << 126) - 1) << 1) + 1;

std::string text128(__int128 x) {
  if (x == 0) return "0";
  const bool negative = x < 0;
  std::string digits;
  while (x != 0) {
    const int digit = static_cast<int>(x % 10);
    digits.insert(digits.begin(), static_cast<char>('0' + (negative ? -digit : digit)));
    x /= 10;
  }
  return negative ? "-" + digits : digits;
}

// Interwal z siatki: boost::rational<int> po normalizacji musi miec te same skladowe co para
// (num, den) w Lean, inaczej porownanie dotyczyloby innego wejscia.
rational<int> gridRational(int num, int den) {
  const rational<int> r(num, den);
  EXPECT_EQ(r.numerator(), num) << num << "/" << den;
  EXPECT_EQ(r.denominator(), den) << num << "/" << den;
  return r;
}

std::string readRow(const CppReadRow &row) { return std::format("a={}/{} b={}/{} i={}", row.a1, row.a2, row.b1, row.b2, row.i); }

std::string pairTailRow(const CppPairTailRow &row) {
  return std::format("s={}/{} t={}/{} W={}", row.s1, row.s2, row.t1, row.t2, row.w);
}

}  // namespace

TEST(ProofOracle, floorDivCpp_table) {
  // covers: soperations.floor-div.1~1
  int undefined = 0;
  for (const auto &row : kCppDivisionRows) {
    const bool ub = row.b == 0 || (row.a == kInt64Min && row.b == -1);
    ASSERT_EQ(row.floorDefined, !ub) << "a=" << row.a << " b=" << row.b;
    if (ub) {
      ++undefined;
      continue;
    }
    ASSERT_EQ(floorDiv(row.a, row.b), row.floorDiv) << "a=" << row.a << " b=" << row.b;
  }
  ASSERT_GT(undefined, 0);
}

TEST(ProofOracle, roundedAwayFromZeroCpp_table) {
  // covers: soperations.rounded-away-from-zero.1~1
  int undefined = 0;
  for (const auto &row : kCppDivisionRows) {
    const bool ub = row.b == 0 || (row.a == kInt64Min && row.b == -1);
    ASSERT_EQ(row.roundedDefined, !ub) << "a=" << row.a << " b=" << row.b;
    if (ub) {
      ++undefined;
      continue;
    }
    ASSERT_EQ(roundedAwayFromZero(row.a, row.b), row.rounded) << "a=" << row.a << " b=" << row.b;
  }
  ASSERT_GT(undefined, 0);
}

TEST(ProofOracle, saturatedIndexCpp_table) {
  // covers: soperations.saturated-index.1~1
  for (const auto &row : kCppSaturatedIndexRows)
    ASSERT_EQ(saturatedIndex(row.index), row.result) << "index=" << text128(row.index);
}

TEST(ProofOracle, saturatedTailCpp_table) {
  // covers: soperations.saturated-tail.1~1
  int undefined = 0;
  for (const auto &row : kCppSaturatedTailRows) {
    const std::string at = "N=" + text128(row.numerator) + " D=" + text128(row.denominator);
    // C++ liczy (numerator + denominator) - 1, wiec UB jest juz sama suma ponad zakres __int128.
    const bool ub = row.numerator > kInt128Max - row.denominator;
    ASSERT_EQ(row.defined, !ub) << at;
    if (ub) {
      ++undefined;
      continue;
    }
    ASSERT_EQ(saturatedTail(row.numerator, row.denominator), row.tail) << at;
  }
  ASSERT_GT(undefined, 0);
}

TEST(ProofOracle, hashLeftCountCpp_table) {
  // covers: soperations.hash-left-count.1~1
  for (const auto &row : kCppReadRows)
    ASSERT_EQ(hashLeftCount(gridRational(row.a1, row.a2), gridRational(row.b1, row.b2), row.i), row.leftCount) << readRow(row);
}

TEST(ProofOracle, hashCpp_table) {
  // covers: soperations.hash.1~1, soperations.hash.3~1
  for (const auto &row : kCppReadRows) {
    int pos         = -1;
    const bool from = Hash(gridRational(row.a1, row.a2), gridRational(row.b1, row.b2), row.i, pos);
    ASSERT_EQ(from, row.fromB) << readRow(row);
    ASSERT_EQ(pos, row.pos) << readRow(row);
  }
}

TEST(ProofOracle, divCpp_table) {
  // covers: soperations.div.2~1
  for (const auto &row : kCppReadRows)
    ASSERT_EQ(Div(gridRational(row.a1, row.a2), gridRational(row.b1, row.b2), row.i), row.div) << readRow(row);
}

TEST(ProofOracle, modCpp_table) {
  // covers: soperations.mod.2~1
  for (const auto &row : kCppReadRows)
    ASSERT_EQ(Mod(gridRational(row.a1, row.a2), gridRational(row.b1, row.b2), row.i), row.mod) << readRow(row);
}

TEST(ProofOracle, subtractCpp_table) {
  // covers: soperations.subtract.2~1
  for (const auto &row : kCppReadRows)
    ASSERT_EQ(Subtract(gridRational(row.a1, row.a2), gridRational(row.b1, row.b2), row.i), row.subtract) << readRow(row);
}

TEST(ProofOracle, addCpp_table) {
  // covers: soperations.add.2~1
  for (const auto &row : kCppReadRows)
    ASSERT_EQ(Add(gridRational(row.a1, row.a2), gridRational(row.b1, row.b2), row.i), row.add) << readRow(row);
}

TEST(ProofOracle, agseStartupLatencyCpp_table) {
  // covers: soperations.agse-startup-latency.1~1
  for (const auto &row : kCppAgseRows)
    ASSERT_EQ(AgseStartupLatency(row.f, row.h, row.w), row.tail) << "F=" << row.f << " h=" << row.h << " W=" << row.w;
}

TEST(ProofOracle, agseLogicalOriginCpp_table) {
  // covers: soperations.agse-logical-origin.1~1
  for (const auto &row : kCppAgseOriginRows)
    ASSERT_EQ(AgseLogicalOrigin(row.f, row.h, row.length, row.os), row.origin)
        << "F=" << row.f << " h=" << row.h << " length=" << row.length << " Os=" << row.os;
}

TEST(ProofOracle, addStartupLatencyCpp_table) {
  // covers: soperations.add-startup-latency.2~1
  for (const auto &row : kCppPairTailRows)
    ASSERT_EQ(AddStartupLatency(gridRational(row.s1, row.s2), gridRational(row.t1, row.t2), row.w), row.add) << pairTailRow(row);
}

TEST(ProofOracle, subtractStartupLatencyCpp_table) {
  // covers: soperations.subtract-startup-latency.2~1
  for (const auto &row : kCppPairTailRows)
    ASSERT_EQ(SubtractStartupLatency(gridRational(row.s1, row.s2), gridRational(row.t1, row.t2), row.w), row.subtract)
        << pairTailRow(row);
}

TEST(ProofOracle, nthetaStartupLatencyCpp_table) {
  // covers: soperations.n-theta-startup-latency.2~1
  for (const auto &row : kCppPairTailRows)
    ASSERT_EQ(NThetaStartupLatency(gridRational(row.s1, row.s2), gridRational(row.t1, row.t2), row.w), row.ntheta)
        << pairTailRow(row);
}

TEST(ProofOracle, thetaStartupLatencyCpp_table) {
  // covers: soperations.theta-startup-latency.2~1
  for (const auto &row : kCppThetaTailRows)
    ASSERT_EQ(
        ThetaStartupLatency(gridRational(row.s1, row.s2), gridRational(row.t1, row.t2), gridRational(row.o1, row.o2), row.w),
        row.tail)
        << std::format("s={}/{} t={}/{} o={}/{} W={}", row.s1, row.s2, row.t1, row.t2, row.o1, row.o2, row.w);
}

TEST(ProofOracle, phaseStartupLatencyCpp_table) {
  // covers: soperations.phase-startup-latency.2~1
  for (const auto &row : kCppPhaseTailRows)
    ASSERT_EQ(PhaseStartupLatency(gridRational(row.k1, row.k2), gridRational(row.r1, row.r2), row.w), row.tail)
        << std::format("k={}/{} r={}/{} W={}", row.k1, row.k2, row.r1, row.r2, row.w);
}

TEST(ProofOracle, hashStartupLatencyCpp_table) {
  // covers: soperations.hash-startup-latency.4~1
  for (const auto &row : kCppHashTailRows)
    ASSERT_EQ(HashStartupLatency(gridRational(row.a1, row.a2), gridRational(row.b1, row.b2), row.wa, row.wb), row.tail)
        << std::format("a={}/{} b={}/{} WA={} WB={}", row.a1, row.a2, row.b1, row.b2, row.wa, row.wb);
}
