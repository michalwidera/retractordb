#include <gtest/gtest.h>

#include <boost/rational.hpp>
#include <format>
#include <set>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

#include "rdbResult.hpp"
#include "retractor/lib/qTree.hpp"
#include "retractor/lib/token.hpp"

// ctest -R '^ut_qTree' -V

// covers: qtree.q-tree.1~1
static_assert(!std::is_convertible_v<qTree *, std::vector<query> *>);

using rational = boost::rational<int>;

static query makeQuery(const std::string &id, int num = 1, int den = 1) { return query(rational(num, den), id); }

// ============================================================
// exists()
// ============================================================

TEST(qTree, exists_returns_true_when_query_present) {
  // covers: qtree.q-tree.7~1
  qTree qt;
  qt.push_back(makeQuery("alpha"));
  EXPECT_TRUE(qt.exists("alpha"));
}

TEST(qTree, exists_returns_false_when_query_absent) {
  // covers: qtree.q-tree.7~1
  qTree qt;
  qt.push_back(makeQuery("alpha"));
  EXPECT_FALSE(qt.exists("beta"));
}

TEST(qTree, exists_returns_false_on_empty_tree) {
  qTree qt;
  EXPECT_FALSE(qt.exists("anything"));
}

// ============================================================
// getQuery()
// ============================================================

TEST(qTree, getQuery_returns_correct_query) {
  // covers: qtree.q-tree.7~1
  qTree qt;
  qt.push_back(makeQuery("s1"));
  qt.push_back(makeQuery("s2"));
  EXPECT_EQ(qt.getQuery("s1").id, "s1");
  EXPECT_EQ(qt.getQuery("s2").id, "s2");
}

// Nazwa spoza planu to warunek wstepny getQuery(): odwolania z tresci planu odrzuca wczesniej
// compiler::checkStreamReferences, nazwy od klienta sprawdzaja exists() ich wolajacy. Zlamany
// warunek konczy proces przez rdb::fatal (RDB_ASSERT) - do 2026-10 byl to std::logic_error.
TEST(qTree, getQuery_throws_logic_error_when_not_found) {
  // covers: qtree.q-tree.7~1
  qTree qt;
  qt.push_back(makeQuery("s1"));
  EXPECT_DEATH(static_cast<void>(qt.getQuery("missing")), "FATAL: .*missing");
}

// Pusta nazwa nie jest bledem PLANU - zaden tekst RQL jej nie wytwarza - wiec to niezmiennik.
TEST(qTree, getQuery_fatals_on_empty_name) {
  // covers: qtree.q-tree.7~1
  qTree qt;
  EXPECT_DEATH(static_cast<void>(qt.getQuery("")), "FATAL: qTree::getQuery: query name is empty");
}

// ============================================================
// getQuery() - blizniacze nazwy
// ============================================================

// Dwa wezly o TEJ SAMEJ nazwie sa stanem DOZWOLONYM planu, nie defektem:
// validateSubstratNameUniqueness pyta o rownosc programu, nie o unikalnosc nazwy, a przy
// RDB_OPT_DEDUP_SUBSTRATES=OFF oba dochodza do wykonania. Kompilator stoi na tym, ze
// wyszukanie po nazwie wskazuje PIERWSZE wystapienie - i to jest jedyne miejsce, ktore
// tej semantyki pilnuje. Kazda proba zastapienia skanu czyms szybszym (indeks, zapamietana
// pozycja) musi ja odtworzyc, inaczej wyszukanie zwraca inny wezel niz kompilator zalozyl.

TEST(qTree, getQuery_returns_first_of_twin_names) {
  qTree qt;
  qt.push_back(makeQuery("x", 1, 2));  // pierwszy
  qt.push_back(makeQuery("x", 1, 3));  // blizniak o rownej nazwie

  // Zdanie "pierwsze wystapienie" jest twierdzeniem, a nie tautologia, dopiero gdy oba
  // wezly sa rozroznialne. Bez tych dwoch asercji test przeszedlby takze wtedy, gdyby
  // wyszukanie zwracalo drugi wezel.
  ASSERT_NE(&qt[0], &qt[1]);
  ASSERT_NE(qt[0].rInterval, qt[1].rInterval);

  EXPECT_EQ(&qt.getQuery("x"), &qt[0]);
  EXPECT_EQ(qt.getQuery("x").rInterval, rational(1, 2));

  // operator[](nazwa) i getDelta() przechodza przez getQuery - ta sama semantyka.
  EXPECT_EQ(&qt["x"], &qt[0]);
  EXPECT_EQ(qt.getDelta("x"), rational(1, 2));
}

// Kontrprzyklad z #272. Podpowiedz pozycyjna uzbrojona na ukladzie [a, x, x'] potwierdza sie
// na sprawdzeniu "czy [1].id == x", a mimo to po skasowaniu 'a' pozycja 1 trzyma juz blizniaka.
// Uklad powstaje w compiler::factorMatchedHashTimeMoves (push_back, a potem erase), a
// compile() biegnie na ZYWYM drzewie przy imporcie ad-hoc (executorsm::getAdHoc), wiec nie
// jest hipotetyczny.
TEST(qTree, getQuery_keeps_first_occurrence_after_plan_shift) {
  qTree qt;
  qt.push_back(makeQuery("a", 1, 1));
  qt.push_back(makeQuery("x", 1, 2));  // pierwszy
  qt.push_back(makeQuery("x", 1, 3));  // blizniak

  static_cast<void>(qt.getQuery("x"));  // uzbrojenie ewentualnej podpowiedzi
  qt.erase(qt.begin());                 // [x, x'] - pozycje przesuniete o jeden

  ASSERT_EQ(qt.size(), 2u);
  ASSERT_NE(qt[0].rInterval, qt[1].rInterval);

  EXPECT_EQ(&qt.getQuery("x"), &qt[0]);
  EXPECT_EQ(qt.getQuery("x").rInterval, rational(1, 2));
}

// exists() nie rozstrzyga, ktory wezel - ale ma odpowiadac TAK na nazwe blizniacza.
TEST(qTree, exists_true_for_twin_names) {
  qTree qt;
  qt.push_back(makeQuery("x", 1, 2));
  qt.push_back(makeQuery("x", 1, 3));
  EXPECT_TRUE(qt.exists("x"));
}

// ============================================================
// operator[]
// ============================================================

TEST(qTree, bracket_operator_returns_correct_query) {
  // covers: qtree.q-tree.7~1
  qTree qt;
  qt.push_back(makeQuery("x"));
  EXPECT_EQ(qt["x"].id, "x");
}

// Obie postacie indeksu MUSZA byc osiagalne naraz. Bez `using std::vector<query>::operator[]`
// w qTree.hpp wersja pozycyjna jest ukryta przez wersje po nazwie i ten test nie kompiluje sie -
// to jest cala jego tresc, wiec nie wolno go usunac jako "oczywistego".
TEST(qTree, bracket_operator_takes_position_and_name) {
  // covers: qtree.q-tree.1~1
  qTree qt;
  qt.push_back(makeQuery("pierwszy"));
  qt.push_back(makeQuery("drugi"));

  const std::size_t second = 1;
  EXPECT_EQ(qt[0].id, "pierwszy");     // literal calkowity -> pozycja
  EXPECT_EQ(qt[second].id, "drugi");   // zmienna calkowita -> pozycja
  EXPECT_EQ(qt["drugi"].id, "drugi");  // literal napisowy  -> nazwa
  EXPECT_EQ(qt[std::string("pierwszy")].id, "pierwszy");
}

// ============================================================
// getDelta()
// ============================================================

TEST(qTree, getDelta_returns_rInterval) {
  // covers: qtree.q-tree.8~1
  qTree qt;
  qt.push_back(makeQuery("q", 3, 4));
  EXPECT_EQ(qt.getDelta("q"), rational(3, 4));
}

// ============================================================
// sort()
// ============================================================

TEST(qTree, sort_orders_by_rInterval_ascending) {
  // covers: qtree.q-tree.6~2
  qTree qt;
  qt.push_back(makeQuery("slow", 3, 1));
  qt.push_back(makeQuery("fast", 1, 2));
  qt.push_back(makeQuery("mid", 1, 1));

  qt.sort();

  EXPECT_EQ(qt.at(0).id, "fast");
  EXPECT_EQ(qt.at(1).id, "mid");
  EXPECT_EQ(qt.at(2).id, "slow");
}

// Wezly o rownym interwale uklada nazwa - niezaleznie od kolejnosci wstawiania i od algorytmu
// sortowania (#280). 200 wezlow, bo ponizej 17 (libstdc++) i 25 (libc++) std::ranges::sort jest
// sortowaniem przez wstawianie: remisy wychodzily z niego w kolejnosci wejsciowej na obu
// bibliotekach i roznica miedzy nimi zaczynala sie dopiero powyzej tych progow.
TEST(qTree, sort_orders_equal_intervals_by_name_whatever_the_insertion_order) {
  // covers: qtree.q-tree.6~2
  constexpr int kNodes = 200;
  std::vector<std::string> names;
  for (int i = 0; i < kNodes; ++i)
    names.push_back(std::format("s{:03}", i));

  // Te same wezly w dwoch kolejnosciach wstawiania: rosnaco po nazwie i rozrzucone krokiem
  // wzglednie pierwszym z liczba wezlow, wiec kazda nazwa wchodzi dokladnie raz.
  qTree ascending;
  qTree scattered;
  for (int i = 0; i < kNodes; ++i) {
    ascending.push_back(makeQuery(names[i], 1 + i % 2, 10));
    const int j = (i * 73 + 11) % kNodes;
    scattered.push_back(makeQuery(names[j], 1 + j % 2, 10));
  }

  ascending.sort();
  scattered.sort();

  // Najpierw interwal 1/10 (numery parzyste) po nazwie, potem 1/5 (nieparzyste) po nazwie.
  std::vector<std::string> expected;
  for (const int parity : {0, 1})
    for (int i = parity; i < kNodes; i += 2)
      expected.push_back(names[i]);

  ASSERT_EQ(ascending.size(), expected.size());
  ASSERT_EQ(scattered.size(), expected.size());
  for (size_t position = 0; position < expected.size(); ++position) {
    EXPECT_EQ(ascending.at(position).id, expected[position]) << "position " << position;
    EXPECT_EQ(scattered.at(position).id, expected[position]) << "position " << position;
  }
}

// Wezly rowne w obu kluczach zostaja w kolejnosci planu. Plan moze je miec: parser nie odrzuca
// powtorzonej dyrektywy ani powtorzonej nazwy strumienia, a o tym, ktora kopia przezyje
// topologicalSort(), decyduje jej miejsce w wektorze (#280).
TEST(qTree, sort_keeps_the_plan_order_of_nodes_equal_in_interval_and_name) {
  // covers: qtree.q-tree.6~2
  constexpr int kCopies = 150;
  qTree qt;
  // Jedna nazwa, na przemian dwa interwaly; `filename` niesie numer wstawienia.
  for (int i = 0; i < 2 * kCopies; ++i) {
    query node    = makeQuery("twin", 1 + i % 2, 10);
    node.filename = std::to_string(i);
    qt.push_back(node);
  }

  qt.sort();

  ASSERT_EQ(qt.size(), static_cast<size_t>(2 * kCopies));
  for (int position = 0; position < 2 * kCopies; ++position) {
    const int parity = position < kCopies ? 0 : 1;
    const int rank   = position < kCopies ? position : position - kCopies;
    EXPECT_EQ(qt.at(position).filename, std::to_string(2 * rank + parity)) << "position " << position;
  }
}

// ============================================================
// topologicalSort()
// ============================================================

TEST(qTree, topologicalSort_single_node_unchanged) {
  qTree qt;
  qt.push_back(makeQuery("only"));
  qt.topologicalSort();
  ASSERT_EQ(qt.size(), 1u);
  EXPECT_EQ(qt.at(0).id, "only");
}

TEST(qTree, topologicalSort_places_dependency_before_dependent) {
  // A zależy od B - po sortowaniu B musi być przed A
  qTree qt;

  query a = makeQuery("A");
  a.lProgram.push_back(token(PUSH_STREAM, std::string("B")));
  qt.push_back(a);

  qt.push_back(makeQuery("B"));

  qt.topologicalSort();

  ASSERT_EQ(qt.size(), 2u);
  EXPECT_EQ(qt.at(0).id, "B");
  EXPECT_EQ(qt.at(1).id, "A");
}

TEST(qTree, topologicalSort_chain_three_nodes) {
  // covers: qtree.q-tree.5~1
  // C zależy od B, B zależy od A. Oryginalna kolejność: C B A. Oczekiwana: A B C.
  qTree qt;

  query c = makeQuery("C");
  c.lProgram.push_back(token(PUSH_STREAM, std::string("B")));
  qt.push_back(c);

  query b = makeQuery("B");
  b.lProgram.push_back(token(PUSH_STREAM, std::string("A")));
  qt.push_back(b);

  qt.push_back(makeQuery("A"));

  qt.topologicalSort();

  ASSERT_EQ(qt.size(), 3u);
  EXPECT_EQ(qt.at(0).id, "A");
  EXPECT_EQ(qt.at(1).id, "B");
  EXPECT_EQ(qt.at(2).id, "C");
}

// ============================================================
// dumpCore()
// ============================================================

TEST(qTree, dumpCore_does_not_crash) {
  // covers: qtree.q-tree.10~1
  qTree qt;
  qt.push_back(makeQuery("s1", 1, 2));
  qt.push_back(makeQuery("s2", 1, 1));
  qt.maxCapacity["s1"] = 10;
  qt.maxCapacity["s2"] = 5;

  // dumpCore() pisze tabele na stdout - to jego zadanie, nie hałas do logu testu.
  testing::internal::CaptureStdout();
  qt.dumpCore();
  const auto output = testing::internal::GetCapturedStdout();
  for (const char *column : {"Idx", "Delta", "Cap", "Name"})
    EXPECT_TRUE(output.contains(column));
  EXPECT_TRUE(output.contains("s1"));
  EXPECT_TRUE(output.contains("s2"));
  EXPECT_TRUE(output.contains("10"));
  EXPECT_TRUE(output.contains("5"));
}

// ============================================================
// getAvailableTimeIntervals()
// ============================================================

TEST(qTree, getAvailableTimeIntervals_returns_unique_intervals) {
  // covers: qtree.q-tree.9~1
  qTree qt;
  qt.push_back(makeQuery("s1", 1, 2));
  qt.push_back(makeQuery("s2", 1, 1));
  qt.push_back(makeQuery("s3", 1, 2));  // duplikat - zbiór nie powtarza

  auto intervals = rdbtest::ok(qt.getAvailableTimeIntervals());

  EXPECT_EQ(intervals.size(), 2u);
  EXPECT_TRUE(intervals.count(rational(1, 2)));
  EXPECT_TRUE(intervals.count(rational(1, 1)));
}

// streamOfInterval (#640): nazwa strumienia wyznaczajacego horyzont - pierwszy o danym interwale,
// z pominieciem dyrektyw; brak takiego to pusty napis.
TEST(qTree, streamOfInterval_returns_first_stream_with_interval) {
  // covers: qtree.q-tree.12~1
  qTree qt;
  qt.push_back(makeQuery(":STORAGE", 1, 2));
  qt.push_back(makeQuery("slow", 1, 1));
  qt.push_back(makeQuery("fast", 1, 2));
  qt.push_back(makeQuery("fast2", 1, 2));

  EXPECT_EQ(qt.streamOfInterval(rational(1, 2)), "fast");
  EXPECT_EQ(qt.streamOfInterval(rational(1, 1)), "slow");
  EXPECT_EQ(qt.streamOfInterval(rational(1, 3)), "");
}

TEST(qTree, getAvailableTimeIntervals_skips_compiler_directives) {
  qTree qt;
  qt.push_back(makeQuery("s1", 1, 1));

  query directive = makeQuery(":STORAGE", 1, 1);
  qt.push_back(directive);

  auto intervals = rdbtest::ok(qt.getAvailableTimeIntervals());
  EXPECT_EQ(intervals.size(), 1u);
}

// Dyrektywa z parsera ma interwal zero. Plan `-c -w` niesie ja do TimeLine bez dataModel,
// wiec dawniej `xretractor plan.rql -c -w 1` z STORAGE konczyl sie FATAL (#474).
TEST(qTree, getAvailableTimeIntervals_skips_directive_with_zero_interval) {
  // covers: qtree.q-tree.9~1
  qTree qt;
  qt.push_back(makeQuery(":STORAGE", 0, 1));
  qt.push_back(makeQuery("s1", 1, 2));

  auto intervals = rdbtest::ok(qt.getAvailableTimeIntervals());
  EXPECT_EQ(intervals, std::set<rational>{rational(1, 2)});
}

TEST(qTree, getAvailableTimeIntervals_fatals_when_rInterval_is_zero) {
  // covers: qtree.q-tree.9~1
  qTree qt;
  qt.push_back(makeQuery("bad", 0, 1));
  EXPECT_DEATH(static_cast<void>(qt.getAvailableTimeIntervals()), "FATAL: .*rInterval is zero");
}

// ============================================================
// planRevision()
// ============================================================
//
// Rewizja opisuje KSZTAŁT planu: długość, kolejność węzłów i nazwę na każdej pozycji. Trzyma
// ją ten, kto buduje strukturę równoległą do planu (dataModel::handles_) i musi wiedzieć,
// kiedy ją przebudować. Testy poniżej pilnują trzech rzeczy: że numer bierze KAŻDA operacja
// zmieniająca kształt, że NIE bierze go zmiana treści węzła, i że dwie drogi kopiowania
// całego drzewa nie potrafią podstawić numeru, który obserwator uzna za swój.

TEST(qTree, planRevision_changes_on_push_back_copy) {
  // covers: qtree.q-tree.2~1
  qTree qt;
  const auto before = qt.planRevision();
  const query node  = makeQuery("alpha");
  qt.push_back(node);
  EXPECT_NE(qt.planRevision(), before);
}

TEST(qTree, planRevision_changes_on_push_back_move) {
  // covers: qtree.q-tree.2~1
  qTree qt;
  const auto before = qt.planRevision();
  qt.push_back(makeQuery("alpha"));
  EXPECT_NE(qt.planRevision(), before);
}

TEST(qTree, planRevision_changes_on_pop_back) {
  // covers: qtree.q-tree.2~1
  qTree qt;
  qt.push_back(makeQuery("alpha"));
  const auto before = qt.planRevision();
  qt.pop_back();
  EXPECT_NE(qt.planRevision(), before);
}

TEST(qTree, planRevision_changes_on_erase_single) {
  // covers: qtree.q-tree.2~1
  qTree qt;
  qt.push_back(makeQuery("alpha"));
  qt.push_back(makeQuery("beta"));
  const auto before = qt.planRevision();
  qt.erase(qt.begin());
  EXPECT_NE(qt.planRevision(), before);
  EXPECT_EQ(qt.at(0).id, "beta");
}

TEST(qTree, planRevision_changes_on_erase_range) {
  // covers: qtree.q-tree.2~1
  qTree qt;
  qt.push_back(makeQuery("alpha"));
  qt.push_back(makeQuery("beta"));
  const auto before = qt.planRevision();
  qt.erase(qt.begin(), qt.end());
  EXPECT_NE(qt.planRevision(), before);
  EXPECT_TRUE(qt.empty());
}

TEST(qTree, planRevision_changes_on_clear) {
  // covers: qtree.q-tree.2~1
  qTree qt;
  qt.push_back(makeQuery("alpha"));
  const auto before = qt.planRevision();
  qt.clear();
  EXPECT_NE(qt.planRevision(), before);
}

TEST(qTree, planRevision_changes_on_replaceAll) {
  // covers: qtree.q-tree.2~1
  qTree qt;
  qt.push_back(makeQuery("alpha"));
  const auto before = qt.planRevision();
  std::vector<query> nodes{makeQuery("beta")};
  qt.replaceAll(std::move(nodes));
  EXPECT_NE(qt.planRevision(), before);
}

TEST(qTree, planRevision_changes_on_sort_even_when_order_already_correct) {
  // covers: qtree.q-tree.2~1
  // sort() jest operacją na kształcie z definicji, a nie z wyniku: kolejność po niej jest
  // nowym stanem także wtedy, gdy wyszła taka sama. Numer bierze zawsze - inaczej trzeba by
  // porównywać plan przed i po, czyli robić dokładnie tę pracę, której numer ma oszczędzić.
  qTree qt;
  qt.push_back(makeQuery("fast", 1, 2));
  qt.sort();
  const auto before = qt.planRevision();
  qt.sort();
  EXPECT_NE(qt.planRevision(), before);
}

TEST(qTree, planRevision_changes_on_topologicalSort) {
  // covers: qtree.q-tree.2~1
  qTree qt;
  query a = makeQuery("A");
  a.lProgram.push_back(token(PUSH_STREAM, std::string("B")));
  qt.push_back(a);
  qt.push_back(makeQuery("B"));

  const auto before = qt.planRevision();
  qt.topologicalSort();
  EXPECT_NE(qt.planRevision(), before);
}

TEST(qTree, planRevision_unchanged_by_node_content) {
  // Granica niezmiennika: at() i operator[] wydają query&, a zmiana pola w miejscu kształtu
  // nie rusza. Dla isOneShot tak ma być - tak właśnie robi executorsm::run w trybie --until-eof.
  qTree qt;
  qt.push_back(makeQuery("alpha"));
  const auto before = qt.planRevision();

  qt.at(0).isOneShot      = true;
  qt["alpha"].rInterval   = rational(1, 4);
  qt.maxCapacity["alpha"] = 7;

  EXPECT_EQ(qt.planRevision(), before);
}

TEST(qTree, planRevision_differs_between_freshly_built_trees) {
  // covers: qtree.q-tree.2~1
  // Numery wydaje jeden dozownik na proces, więc puste drzewo powstałe przy przeładowaniu
  // planu nie może trafić w numer, który ktoś zapamiętał dla innego drzewa.
  qTree first;
  qTree second;
  EXPECT_NE(first.planRevision(), second.planRevision());
}

TEST(qTree, planRevision_copy_carries_source_number_until_first_mutation) {
  // covers: qtree.q-tree.3~1
  // Kopia planu w kanale ad-hoc (executorsm::getAdHoc) niesie numer źródła, bo w tej chwili
  // ma dokładnie jego kształt. Pierwsza mutacja kopii bierze własny numer.
  qTree live;
  live.push_back(makeQuery("alpha"));

  qTree copy = live;
  EXPECT_EQ(copy.planRevision(), live.planRevision());

  copy.push_back(makeQuery("beta"));
  EXPECT_NE(copy.planRevision(), live.planRevision());
  EXPECT_EQ(live.size(), 1u);
}

TEST(qTree, planRevision_assignment_cannot_restore_an_observed_number) {
  // Przeładowanie planu: `*coreInstancePtr = qTree{}`. Obserwator pamięta numer sprzed
  // przypisania, a po nim MUSI zobaczyć inny - inaczej jego struktura równoległa do planu
  // opisywałaby plan, którego już nie ma.
  qTree live;
  live.push_back(makeQuery("alpha"));
  const auto observed = live.planRevision();

  live = qTree{};

  EXPECT_NE(live.planRevision(), observed);
  EXPECT_TRUE(live.empty());
}

TEST(qTree, planRevision_never_matches_the_value_reserved_for_no_observation) {
  // covers: qtree.q-tree.2~1
  // Zero znaczy "jeszcze nic nie obserwowane" u tego, kto numer zapamiętuje, więc żadne
  // żywe drzewo nie ma prawa go nosić.
  qTree qt;
  EXPECT_NE(qt.planRevision(), 0u);
  qt.push_back(makeQuery("alpha"));
  EXPECT_NE(qt.planRevision(), 0u);
}

TEST(qTree, replaceAll_preserves_capacity_and_copy_assignment_carries_revision) {
  // covers: qtree.q-tree.3~1, qtree.q-tree.4~1
  qTree plan;
  plan.push_back(makeQuery("old"));
  plan.maxCapacity["old"] = 17;
  plan.replaceAll({makeQuery("new", 2)});
  ASSERT_EQ(plan.size(), 1U);
  EXPECT_EQ(plan[0].id, "new");
  EXPECT_EQ(plan.maxCapacity, (std::map<std::string, int>{{"old", 17}}));
  qTree copy;
  copy = plan;
  EXPECT_EQ(copy.planRevision(), plan.planRevision());
  EXPECT_EQ(copy[0].id, "new");
  copy.clear();
  EXPECT_NE(copy.planRevision(), plan.planRevision());
  EXPECT_EQ(plan.size(), 1U);
}

TEST(qTree, move_transfers_revision_and_restamps_the_emptied_source) {
  // covers: qtree.q-tree.11~1
  qTree source;
  source.push_back(makeQuery("source"));
  source.maxCapacity["source"] = 42;
  source.variables.push_back({"gain", 7, 1});
  const auto revision = source.planRevision();
  qTree copy          = source;
  qTree target(std::move(source));
  EXPECT_EQ(target.planRevision(), revision);
  ASSERT_EQ(target.size(), 1U);
  EXPECT_EQ(target[0].id, "source");
  EXPECT_EQ(target.maxCapacity.at("source"), 42);
  ASSERT_EQ(target.variables.size(), 1U);
  EXPECT_EQ(target.variables[0].name, "gain");
  EXPECT_TRUE(source.empty());
  EXPECT_NE(source.planRevision(), revision);
  EXPECT_EQ(copy.planRevision(), revision);
  source.push_back(makeQuery("reused"));
  EXPECT_NE(source.planRevision(), target.planRevision());

  qTree destination;
  destination.push_back(makeQuery("replaced"));
  destination = std::move(target);
  EXPECT_EQ(destination.planRevision(), revision);
  EXPECT_EQ(destination[0].id, "source");
  EXPECT_EQ(destination.maxCapacity.at("source"), 42);
  ASSERT_EQ(destination.variables.size(), 1U);
  EXPECT_EQ(destination.variables[0].name, "gain");
  EXPECT_TRUE(target.empty());
  EXPECT_NE(target.planRevision(), revision);
  auto *self  = &destination;
  destination = std::move(*self);
  EXPECT_EQ(destination.planRevision(), revision);
  ASSERT_EQ(destination.size(), 1U);
  EXPECT_EQ(destination[0].id, "source");
}
