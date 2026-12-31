#include <sys/stat.h>  // mkfifo
#include <unistd.h>    // geteuid, chdir, getpid

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
// cpp_int z RQLParser.cpp siega po EOF, ktore antlr4-runtime.h nizej usuwa - stad przed nim.
#include <boost/multiprecision/cpp_int.hpp>

#include "fatalError.hpp"
#include "logCapture.hpp"
#include "rdbResult.hpp"
#include "retractor/lib/compiler.hpp"
#include "retractor/lib/persistentCounter.hpp"
#include "retractor/lib/planSource.hpp"
#include "retractor/lib/qTree.hpp"
#include "retractor/lib/RQLParser.hpp"
#include "retractor/lib/serviceControl.hpp"

// ANTLR usuwa makro EOF; fmt musi byc wczytany wczesniej przez naglowki projektu.
#include <antlr4-runtime/antlr4-runtime.h>

// Kopia jednostki parsera z podmienionym wylacznie w tescie strumieniem ANTLR.
// Nie dodaje zadnego haka ani konwersji do biblioteki produkcyjnej.
namespace {
enum class ParserFault { none, internal, standard, unknown };
ParserFault parserFault = ParserFault::none;
class BoundaryInputStream : public antlr4::ANTLRInputStream {
 public:
  explicit BoundaryInputStream(const std::string &text);
};
}  // namespace

#define ANTLRInputStream BoundaryInputStream
#include "retractor/lib/RQLParser.cpp"
#undef ANTLRInputStream

namespace {
BoundaryInputStream::BoundaryInputStream(const std::string &text) : antlr4::ANTLRInputStream(text) {
  switch (std::exchange(parserFault, ParserFault::none)) {
    case ParserFault::internal:
      throw RQLInternalError{"injected listener invariant"};
    case ParserFault::standard:
      throw std::runtime_error("injected ANTLR failure");
    case ParserFault::unknown:
      throw 521;
    case ParserFault::none:
      break;
  }
}
}  // namespace

/// @brief Wczytywanie zestawu RQL z tekstu - wspolne zrodlo startu z pliku i przeladowania
/// w locie (`xqry --reset`).
///
/// Przedmiotem badania jest jedna rzecz, ktora rozni sie tu od dawnego kodu launchera: zestaw
/// PUSTY nie jest bledem. Do 2026-09-05 pusty plik zapytan konczyl proces bledem parsowania
/// ("Empty file."), przez co udokumentowana w jednostce systemd sciezka "pusty plik = tryb
/// bezczynny" nie dzialala wcale, a Restart=on-failure zapetlal start uslugi.

TEST(PlanSource, empty_text_is_an_empty_plan_not_an_error) {
  // covers: plansource.parse-plan-text.4~1
  qTree plan;
  const PlanSource loaded = parsePlanText(plan, "");

  EXPECT_EQ(loaded.status, "OK");
  EXPECT_TRUE(loaded.lines.empty());
  EXPECT_TRUE(plan.empty());
}

TEST(PlanSource, rotation_counter_preflight_is_read_only_and_preserves_error_class) {
  // covers: plansource.check-rotation-counter.1~1, plansource.check-rotation-counter.2~1, plansource.check-rotation-counter.3~1
  // covers: plansource.check-rotation-counter.4~1, plansource.check-rotation-counter.5~1
  namespace fs           = std::filesystem;
  const std::string file = "preflight_counter";
  fs::remove_all(file);
  qTree plan;
  ASSERT_EQ(parsePlanText(plan, "ROTATION 'preflight_counter'\n").status, "OK");
  EXPECT_TRUE(checkRotationCounter(plan).refusal.empty());
  EXPECT_FALSE(fs::exists(file));
  std::ofstream(file) << "7\n";
  EXPECT_TRUE(checkRotationCounter(plan).refusal.empty());
  std::string saved;
  std::ifstream(file) >> saved;
  EXPECT_EQ(saved, "7");
  std::ofstream(file) << "invalid";
  const auto invalid = checkRotationCounter(plan);
  EXPECT_FALSE(invalid.environment);
  EXPECT_TRUE(invalid.refusal.contains(file));
  fs::remove(file);
  fs::create_directory(file);
  const auto inaccessible = checkRotationCounter(plan);
  EXPECT_TRUE(inaccessible.environment);
  EXPECT_TRUE(inaccessible.refusal.contains(file));
  fs::remove(file);
  qTree empty;
  EXPECT_TRUE(checkRotationCounter(empty).refusal.empty());
}

TEST(PlanSource, timeout_report_covers_sources_filters_and_no_clock) {
  // covers: plansource.device-timeout-report.1~1, plansource.device-timeout-report.2~1, query.effective-device-timeout.1~1
  // covers: query.effective-device-timeout.2~1
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "DECLARE a BYTE STREAM explicit_timeout, 1 DEVICE '/dev/zero' TIMEOUT 0.5\n"
                          "DECLARE a BYTE STREAM inherited, 1 DEVICE '/dev/zero'\n"
                          "DECLARE a BYTE STREAM file_source, 1 BINFILE 'file.bin'\n")
                .status,
            "OK");
  EXPECT_EQ(deviceTimeoutReport(plan, 0.25, false),
            (std::vector<std::string>{"DEVICE stream 'explicit_timeout': effective TIMEOUT 0.5 s (RQL)",
                                      "DEVICE stream 'inherited': effective TIMEOUT 0.25 s (config)"}));
  EXPECT_EQ(deviceTimeoutReport(plan, std::nullopt, false, {"inherited"}),
            (std::vector<std::string>{"DEVICE stream 'inherited': effective TIMEOUT 0 s (default)"}));
  EXPECT_EQ(deviceTimeoutReport(plan, 0.25, true, {"explicit_timeout"}),
            (std::vector<std::string>{"DEVICE stream 'explicit_timeout': effective TIMEOUT 0 s (no-clock)"}));
}

TEST(PlanSource, logical_lines_keep_start_numbers_and_drop_unfinished_statements) {
  // covers: rqlparser.read-logical-lines.1~1, rqlparser.read-logical-lines.2~1, rqlparser.read-logical-lines.3~1
  // covers: rqlparser.read-logical-lines.4~1, rqlparser.read-logical-lines.5~1
  std::istringstream input(" \t\r\n  # ignored\nSELECT \\\n  a\n\nRULE b\nunfinished\\\n");
  EXPECT_EQ(readLogicalLines(input), (std::vector<std::pair<std::string, size_t>>{{"SELECT    a", 3}, {"RULE b", 6}}));
}

TEST(PlanSource, parser_contains_internal_standard_and_unknown_exceptions) {
  // covers: rqlparser.parser-rql-string.8~1
  for (const auto &[kind, expected] :
       std::vector<std::pair<ParserFault, std::string>>{{ParserFault::internal, "injected listener invariant"},
                                                        {ParserFault::standard, "RQL parser: injected ANTLR failure"},
                                                        {ParserFault::unknown, "RQL parser: unknown failure"}}) {
    parserFault = kind;
    qTree plan;
    std::vector<std::string> keywords{"stale"};
    const auto [status, keyword, name] =
        parserRQLString(plan, "DECLARE a INTEGER STREAM src, 1 BINFILE 'src.bin'", keywords, 7, "fault.rql");
    EXPECT_EQ(status, std::string(kInternalCompilerError) + expected);
    EXPECT_EQ(keyword, "UNRECOGNIZED");
    EXPECT_TRUE(name.empty());
    EXPECT_TRUE(keywords.empty());
    EXPECT_TRUE(plan.empty());
    EXPECT_EQ(std::get<0>(parserRQLString(plan, "DECLARE a INTEGER STREAM src, 1 BINFILE 'src.bin'")), "OK");
    EXPECT_TRUE(plan.exists("src"));
  }
}

TEST(PlanSource, parser_overloads_use_line_one_or_the_explicit_source_offset) {
  // covers: rqlparser.parser-rql-string.7~1
  qTree plan;
  std::vector<std::string> keywords;
  LogCapture log;
  const std::string invalid = "\n?";
  EXPECT_TRUE(std::get<0>(parserRQLString(plan, invalid, keywords, 41, "fragment.rql")).starts_with("line 42:"));
  EXPECT_TRUE(log.text().contains("fragment.rql: line 42:"));
  EXPECT_TRUE(std::get<0>(parserRQLString(plan, invalid, keywords)).starts_with("line 2:"));
  EXPECT_TRUE(std::get<0>(parserRQLString(plan, invalid)).starts_with("line 2:"));
}

TEST(PlanSource, parser_status_keywords_and_partial_plan_are_explicit) {
  // covers: rqlparser.parser-rql-string.1~1, rqlparser.parser-rql-string.2~1, rqlparser.parser-rql-string.3~1
  // covers: rqlparser.parser-rql-string.4~1, rqlparser.parser-rql-string.5~1, rqlparser.parser-rql-string.6~1
  // covers: rqlparser.parser-rql-string.9~1
  qTree plan;
  std::vector<std::string> keywords{"stale"};
  const auto [ok, first, name] =
      parserRQLString(plan, "DECLARE a INTEGER STREAM src, 1 TEXTFILE 'data.txt'\nSELECT a STREAM dst FROM src\n", keywords);
  EXPECT_EQ(ok, "OK");
  EXPECT_EQ(first, "DECLARE");
  EXPECT_EQ(name, "src");
  EXPECT_EQ(keywords, (std::vector<std::string>{"DECLARE", "SELECT"}));
  EXPECT_TRUE(plan.exists("src"));
  EXPECT_TRUE(plan.exists("dst"));
  const auto [empty, unrecognized, emptyName] = parserRQLString(plan, "", keywords);
  EXPECT_NE(empty, "OK");
  EXPECT_EQ(unrecognized, "UNRECOGNIZED");
  EXPECT_TRUE(emptyName.empty());
  EXPECT_TRUE(keywords.empty());
  const auto [bad, unknown, noName] = parserRQLString(plan, "SELEKT", keywords);
  EXPECT_NE(bad, "OK");
  EXPECT_EQ(unknown, "UNRECOGNIZED");
  EXPECT_TRUE(noName.empty());
  EXPECT_TRUE(plan.exists("src"));
  const auto [semantic, declared, invalid] =
      parserRQLString(plan, "DECLARE a INTEGER STREAM invalid, 0 TEXTFILE 'data.txt'\n", keywords);
  EXPECT_NE(semantic, "OK");
  EXPECT_EQ(declared, "DECLARE");
  EXPECT_EQ(invalid, "invalid");
}

TEST(PlanSource, file_parser_reports_missing_empty_and_first_invalid_statement) {
  // covers: rqlparser.parser-rql-file-4-test.1~1, rqlparser.parser-rql-file-4-test.2~1, rqlparser.parser-rql-file-4-test.3~1
  // covers: rqlparser.parser-rql-file-4-test.4~1
  const std::string file = "parser_contract.rql";
  std::filesystem::remove(file);
  qTree plan;
  LogCapture log;
  EXPECT_EQ(parserRQLFile_4Test(plan, file), "Unable to open file.");
  EXPECT_TRUE(log.text().contains("Unable to open file"));
  std::ofstream(file) << "# comment only\n";
  EXPECT_EQ(parserRQLFile_4Test(plan, file), "Empty file.");
  std::ofstream(file) << "DECLARE a INTEGER STREAM before, 1 TEXTFILE 'data.txt'\n"
                         "SELEKT broken\n"
                         "DECLARE a INTEGER STREAM after, 1 TEXTFILE 'data.txt'\n";
  EXPECT_NE(parserRQLFile_4Test(plan, file), "OK");
  EXPECT_TRUE(plan.exists("before"));
  EXPECT_FALSE(plan.exists("after"));
  EXPECT_TRUE(log.text().contains("Parsing failed"));
  std::filesystem::remove(file);
}

TEST(PlanSource, internal_compiler_status_is_prefixed_logged_and_recognized) {
  // covers: compiler.internal-compiler-error.1~1, compiler.internal-compiler-error.2~1, compiler.is-internal-compiler-error.1~1
  LogCapture log;
  const auto status = internalCompilerError("audit boundary");
  EXPECT_EQ(status, std::string(kInternalCompilerError) + "audit boundary");
  EXPECT_TRUE(log.text().contains(status));
  EXPECT_TRUE(isInternalCompilerError(status));
  EXPECT_FALSE(isInternalCompilerError("OK"));
  EXPECT_FALSE(isInternalCompilerError("prefix " + status));
}

TEST(PlanSource, comments_and_blank_lines_alone_are_an_empty_plan) {
  // covers: plansource.parse-plan-text.4~1
  qTree plan;
  const PlanSource loaded = parsePlanText(plan, "# tylko komentarz\n\n   \n# i jeszcze jeden\n");

  EXPECT_EQ(loaded.status, "OK");
  EXPECT_TRUE(loaded.lines.empty());
  EXPECT_TRUE(plan.empty());
}

TEST(PlanSource, statements_land_in_the_plan_and_in_the_line_list) {
  // covers: plansource.parse-plan-text.1~1, plansource.parse-plan-text.2~2
  qTree plan;
  const PlanSource loaded = parsePlanText(plan,
                                          "DECLARE a INTEGER STREAM src, 1 FILE 'data.txt'\n"
                                          "SELECT a+1 STREAM dst FROM src\n");

  ASSERT_EQ(loaded.status, "OK");
  ASSERT_EQ(loaded.lines.size(), 2U);
  EXPECT_EQ(loaded.lines[0].first, "src");
  EXPECT_EQ(loaded.lines[1].first, "dst");
  EXPECT_TRUE(plan.exists("src"));
  EXPECT_TRUE(plan.exists("dst"));
}

// `xqry -t` szuka zapytania strumienia po nazwie z tego wykazu. Instancja rodziny nie ma w nim wlasnego wiersza, wiec
// regula z nazwa z `ON` wychodzilaby jako jej zapytanie (#760).
TEST(PlanSource, a_rule_is_listed_without_a_stream_name) {
  // covers: plansource.parse-plan-text.2~2
  qTree plan;
  const PlanSource loaded = parsePlanText(plan,
                                          "DECLARE a INTEGER[2] STREAM src, 1 TEXTFILE 'data.txt'\n"
                                          "SELECT src[$] STREAM ch[2] FROM src\n"
                                          "RULE high ON ch$1 WHEN ch$1[0] > 5 DO DUMP 0 TO 1\n"
                                          "rule all ON ch WHEN 1 = 1 DO DUMP 0 TO 1\n");
  ASSERT_EQ(loaded.status, "OK");
  EXPECT_EQ(loaded.lines,
            (std::vector<std::pair<std::string, std::string>>{{"src", "DECLARE a INTEGER[2] STREAM src, 1 TEXTFILE 'data.txt'"},
                                                              {"ch", "SELECT src[$] STREAM ch[2] FROM src"},
                                                              {"", "RULE high ON ch$1 WHEN ch$1[0] > 5 DO DUMP 0 TO 1"},
                                                              {"", "rule all ON ch WHEN 1 = 1 DO DUMP 0 TO 1"}}));
}

TEST(PlanSource, a_broken_statement_stops_the_load_and_reports_the_reason) {
  qTree plan;
  testing::internal::CaptureStderr();
  const PlanSource loaded = parsePlanText(plan, "SELECT ((( STREAM dst FROM src\n");
  testing::internal::GetCapturedStderr();

  EXPECT_NE(loaded.status, "OK");
  EXPECT_TRUE(loaded.lines.empty());
}

/// Instrukcje po pierwszej bledna nie sa juz czytane. Zestaw czesciowo wczytany bylby gorszy
/// od zadnego: skompilowalby sie i policzyl COS INNEGO, niz operator zapisal w pliku.
TEST(PlanSource, load_stops_at_the_first_bad_statement) {
  // covers: plansource.parse-plan-text.3~1
  qTree plan;
  testing::internal::CaptureStderr();
  const PlanSource loaded = parsePlanText(plan,
                                          "DECLARE a INTEGER STREAM src, 1 FILE 'data.txt'\n"
                                          "SELECT ((( STREAM broken FROM src\n"
                                          "SELECT a+2 STREAM never FROM src\n");
  testing::internal::GetCapturedStderr();

  EXPECT_NE(loaded.status, "OK");
  ASSERT_EQ(loaded.lines.size(), 1U);
  EXPECT_EQ(loaded.lines[0].first, "src");
  EXPECT_FALSE(plan.exists("never"));
}

/// Nazwy roszczone na magistrali to wszystkie wezly poza dyrektywami: dyrektywa nie jest
/// strumieniem i nie ma czego roscic, a nazwanie jej tak konczyloby sie kolizja kazdych
/// dwoch planow uzywajacych STORAGE.
TEST(PlanSource, directives_do_not_claim_stream_names) {
  // covers: plansource.plan-stream-names.1~1, plansource.plan-counter-path.1~1
  qTree plan;
  const PlanSource loaded = parsePlanText(plan,
                                          "STORAGE 'temp'\n"
                                          "DECLARE a INTEGER STREAM src, 1 FILE 'data.txt'\n");
  ASSERT_EQ(loaded.status, "OK");

  const std::vector<std::string> claimed = planStreamNames(plan);
  EXPECT_EQ(claimed.size(), 1U);
  EXPECT_EQ(claimed.front(), "src");
  EXPECT_TRUE(planCounterPath(plan).empty());
}

/// Nazwa strumienia nie chroni pliku danych: klauzula `FILE` odrywa nazwe pliku od nazwy
/// zapytania, wiec magistrala musi dostac osobno ZNORMALIZOWANE sciezki magazynow.
TEST(PlanSource, stores_follow_the_file_clause_and_the_storage_directive) {
  // covers: plansource.plan-store-paths.1~1, plansource.plan-store-paths.2~1
  qTree plan;
  const PlanSource loaded = parsePlanText(plan,
                                          "STORAGE 'temp'\n"
                                          "DECLARE a INTEGER STREAM src, 1 FILE 'data.txt'\n"
                                          "SELECT a+1 STREAM dst FROM src\n"
                                          "SELECT a+2 STREAM aliased FROM src FILE 'shared'\n");
  ASSERT_EQ(loaded.status, "OK");

  // Deklaracji nie ma na liscie: `data.txt` jest zrodlem TYLKO DO ODCZYTU (TEXTSOURCE),
  // a wiele serwerow czytajacych jeden plik jest poprawne.
  EXPECT_EQ(planStorePaths(plan, {}), (std::vector<std::string>{absolutePathOf("temp/dst"), absolutePathOf("temp/shared")}));
}

/// Strumien MEMORY zyje w pamieci procesu i nie dotyka systemu plikow - roszczenie jego
/// sciezki byloby konfliktem o nic. Obie drogi do tego typu (VOLATILE i STORAGE memory)
/// musza dawac ten sam wynik, bo w wykonaniu obie koncza sie tym samym akcesorem.
TEST(PlanSource, memory_streams_do_not_claim_a_store) {
  // covers: plansource.plan-store-paths.2~1
  qTree plan;
  const PlanSource loaded = parsePlanText(plan,
                                          "DECLARE a INTEGER STREAM src, 1 FILE 'data.txt'\n"
                                          "SELECT a+1 STREAM vol FROM src VOLATILE\n"
                                          "SELECT a+2 STREAM mem FROM src STORAGE memory\n"
                                          "SELECT a+3 STREAM disk FROM src\n");
  ASSERT_EQ(loaded.status, "OK");

  EXPECT_EQ(planStorePaths(plan, {}), (std::vector<std::string>{absolutePathOf("disk")}));
}

/// Domyslny katalog z konfiguracji wchodzi tylko wtedy, gdy plan nie ma wlasnej dyrektywy -
/// ta sama regula pierwszenstwa, co przy budowie planu w launcherze. Bez tego parametru
/// rezerwacja wskazywalaby katalog roboczy, a plan pisalby gdzie indziej.
TEST(PlanSource, default_storage_dir_yields_to_the_storage_directive) {
  // covers: plansource.plan-storage-dir.1~1, plansource.plan-store-paths.1~1
  qTree bare;
  ASSERT_EQ(parsePlanText(bare,
                          "DECLARE a INTEGER STREAM src, 1 FILE 'data.txt'\n"
                          "SELECT a+1 STREAM dst FROM src\n")
                .status,
            "OK");
  EXPECT_EQ(planStorageDir(bare, "/opt/rdb"), "/opt/rdb");
  EXPECT_EQ(planStorePaths(bare, "/opt/rdb"), (std::vector<std::string>{absolutePathOf("/opt/rdb/dst")}));

  qTree directed;
  ASSERT_EQ(parsePlanText(directed,
                          "STORAGE 'temp'\n"
                          "DECLARE a INTEGER STREAM src, 1 FILE 'data.txt'\n"
                          "SELECT a+1 STREAM dst FROM src\n")
                .status,
            "OK");
  EXPECT_EQ(planStorePaths(directed, "/opt/rdb"), (std::vector<std::string>{absolutePathOf("temp/dst")}));
}

/// Dwa strumienie jednego planu wskazujace jeden plik daja JEDEN wpis. Roszczenie porownuje
/// plany miedzy soba, wiec duplikat zajalby wpis w slocie i niczego nie wniosl.
TEST(PlanSource, aliased_streams_claim_one_store_once) {
  // covers: plansource.plan-store-paths.3~1
  qTree plan;
  const PlanSource loaded = parsePlanText(plan,
                                          "DECLARE a INTEGER STREAM src, 1 FILE 'data.txt'\n"
                                          "SELECT a+1 STREAM one FROM src FILE 'shared'\n"
                                          "SELECT a+2 STREAM two FROM src FILE 'shared'\n");
  ASSERT_EQ(loaded.status, "OK");

  EXPECT_EQ(planStorePaths(plan, {}), (std::vector<std::string>{absolutePathOf("shared")}));
}

/// :ROTATION zachowuje historie strumieni plikowych, wiec ich pliki ida do archiwum. Strumien MEMORY
/// danych na dysku nie ma, a jego .desc i .meta to konfiguracja POPRZEDNIEGO przebiegu: magazyn bierze
/// TYPE i RETMEMORY z wczytanego .desc, nie z planu, wiec .desc sprzed 108a5e94 przywracal przy
/// rotacji pierscien bez granicy. Obie drogi do MEMORY (VOLATILE i STORAGE memory) musza dac to samo.
TEST(PlanSource, rotation_drops_only_the_configuration_of_memory_streams) {
  // covers: plansource.drop-stale-plan-artifacts.4~2
  namespace fs       = std::filesystem;
  const fs::path dir = "rotation_store";
  fs::remove_all(dir);
  fs::remove("rotation_counter.txt");
  fs::create_directory(dir);

  qTree plan;
  const PlanSource loaded = parsePlanText(plan,
                                          "ROTATION 'rotation_counter.txt'\n"
                                          "STORAGE 'rotation_store'\n"
                                          "DECLARE a INTEGER STREAM src, 1 FILE 'data.txt'\n"
                                          "SELECT a+1 STREAM vol FROM src VOLATILE\n"
                                          "SELECT a+2 STREAM mem FROM src STORAGE memory\n"
                                          "SELECT a+3 STREAM disk FROM src\n");
  ASSERT_EQ(loaded.status, "OK");
  compiler cm(plan);
  ASSERT_EQ(cm.compile(), "OK");

  for (const std::string file : {"vol.desc", "vol.meta", "mem.desc", "mem.meta", "disk", "disk.desc", "disk.meta"})
    std::ofstream(dir / file) << "stale";

  ASSERT_RDB_OK(dropStalePlanArtifacts(plan));

  for (const std::string file :
       {"vol.desc", "vol.meta", "vol.meta.old0", "mem.desc", "mem.meta", "mem.meta.old0", "disk", "disk.meta", "disk.desc.old0"})
    EXPECT_FALSE(fs::exists(dir / file)) << file;
  for (const std::string file : {"disk.old0", "disk.desc", "disk.meta.old0"})
    EXPECT_TRUE(fs::exists(dir / file)) << file;

  fs::remove_all(dir);
  fs::remove("rotation_counter.txt");
}

/// Sprawdzenie `.desc` deklaracji przy starcie nie rzuca (#511). stat() na dowiazaniu do samego
/// siebie konczy sie ELOOP, a std::filesystem::exists bez error_code zamienia to w filesystem_error,
/// ktorego rdzen nie obsluguje. Wpis zostaje na miejscu - odmowe z przyczyna da dalej kontrola
/// deskryptorow przy otwarciu magazynu.
TEST(PlanSource, unreadable_declaration_descriptor_does_not_throw) {
  // covers: plansource.drop-stale-plan-artifacts.2~1
  namespace fs       = std::filesystem;
  const fs::path dir = "eloop_store";
  fs::remove_all(dir);
  fs::create_directory(dir);

  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "STORAGE 'eloop_store'\n"
                          "DECLARE a INTEGER STREAM src, 1 TEXTFILE 'data.txt'\n"
                          "SELECT a+1 STREAM dst FROM src\n")
                .status,
            "OK");
  compiler cm(plan);
  ASSERT_EQ(cm.compile(), "OK");

  fs::create_symlink("src.desc", dir / "src.desc");  // dowiazanie do samego siebie: stat() daje ELOOP
  std::error_code ec;
  ASSERT_FALSE(fs::exists(dir / "src.desc", ec));
  ASSERT_EQ(ec, std::errc::too_many_symbolic_link_levels) << "kontrola dodatnia: wpis ma dawac ELOOP";

  EXPECT_NO_THROW(ASSERT_RDB_OK(dropStalePlanArtifacts(plan)));
  EXPECT_TRUE(fs::is_symlink(dir / "src.desc"));

  fs::remove_all(dir);
}

namespace {

/// Plan z trzema rodzajami wezlow plikowych: segmenty retencji, klauzula FILE i wezel posredni.
const std::string kFamilyPlan =
    "STORAGE 'family_store'\n"
    "DECLARE a INTEGER STREAM src, 1 FILE 'data.txt'\n"
    "SELECT a+1 STREAM seg FROM src RETENTION 5 2 STORAGE DIRECT\n"
    "SELECT a+2 STREAM named FROM src FILE 'named.dat'\n"
    "SELECT * STREAM sum FROM SUMC(src@(1,3))\n";

/// Nazwa wezla posredniego, ktory kompilator wydzielil z `src@(1,3)`.
std::string intermediateOf(const qTree &plan) {
  for (const auto &q : plan)
    if (q.isSubstrat) return q.id;
  return {};
}

std::vector<std::string> familyFiles(const std::string &intermediate) {
  return {"seg",
          "seg.shadow",
          "seg.desc",
          "seg.meta",
          "seg.meta.shadow",
          "seg_segment_0",
          "seg_segment_0.shadow",
          "seg_segment_12",
          "named.desc",
          "named.dat",
          "named.dat.meta",
          "named.dat.shadow",
          "named.dat_segment_3",
          intermediate,
          intermediate + ".desc",
          intermediate + ".meta"};
}

}  // namespace

/// Bez :ROTATION start kasuje PELNA rodzine plikow kazdego wezla planu. Do 2026-09-27 znikaly tylko
/// `<id>`, `<id>.desc` i `<id>.meta` strumieni z linii zapisu: segmenty `RETENTION c s` wracaly pod
/// swieze metadane (FatalError przy drugim starcie), a pliki wezlow posrednich rosly miedzy restartami.
/// Pliki podobne z nazwy, ale spoza rodziny, zostaja.
TEST(PlanSource, start_drops_whole_file_families_of_every_plan_node) {
  // covers: plansource.drop-stale-plan-artifacts.1~1, plansource.drop-stale-plan-artifacts.3~1
  namespace fs       = std::filesystem;
  const fs::path dir = "family_store";
  fs::remove_all(dir);
  fs::create_directory(dir);

  qTree plan;
  ASSERT_EQ(parsePlanText(plan, kFamilyPlan).status, "OK");
  compiler cm(plan);
  ASSERT_EQ(cm.compile(), "OK");
  const std::string intermediate = intermediateOf(plan);
  ASSERT_FALSE(intermediate.empty());

  const std::vector<std::string> strangers{"seg_segment_x", "seg_segment_", "segment", "seg2.desc", "src.desc", "other"};
  for (const auto &file : familyFiles(intermediate))
    std::ofstream(dir / file) << "stale";
  for (const auto &file : strangers)
    std::ofstream(dir / file) << "keep";

  ASSERT_RDB_OK(dropStalePlanArtifacts(plan));

  for (const auto &file : familyFiles(intermediate))
    EXPECT_FALSE(fs::exists(dir / file)) << file;
  for (const auto &file : strangers)
    EXPECT_TRUE(fs::exists(dir / file)) << file;

  fs::remove_all(dir);
}

namespace {

std::string contentOf(const std::filesystem::path &file) {
  std::ifstream input(file, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// Katalog magazynu i skompilowany plan kFamilyPlan, opcjonalnie pod :ROTATION z licznikiem w tym katalogu.
struct FamilyStore {
  std::filesystem::path dir     = "family_store";
  std::filesystem::path counter = dir / "counter";
  qTree plan;
  std::vector<std::string> files;

  explicit FamilyStore(const bool rotation) {
    std::filesystem::remove_all(dir);
    std::filesystem::create_directory(dir);
    EXPECT_EQ(parsePlanText(plan, (rotation ? "ROTATION '" + counter.string() + "'\n" : "") + kFamilyPlan).status, "OK");
    EXPECT_EQ(compiler(plan).compile(), "OK");
    files = familyFiles(intermediateOf(plan));
  }
  ~FamilyStore() { std::filesystem::remove_all(dir); }

  void leave(const std::string &content) const {
    for (const auto &file : files)
      std::ofstream(dir / file) << content;
  }

  /// Cala rodzina jest w archiwum o tym numerze i nie ma jej pod nazwami roboczymi; deskryptor zostaje.
  void expectArchived(const int number, const std::string &content) const {
    for (const auto &file : files) {
      const bool descriptor = file.ends_with(".desc");
      EXPECT_EQ(std::filesystem::exists(dir / file), descriptor) << file;
      if (!descriptor) {
        EXPECT_EQ(contentOf(dir / (file + ".old" + std::to_string(number))), content) << file;
      }
    }
  }
};

}  // namespace

/// Pod :ROTATION cala rodzina wezla plikowego, takze posredniego, idzie do archiwum. Do 0.1.16 zostawala
/// na miejscu, nowa sesja dopisywala do niej, a strumien siegajacy w historie dostawal NULL (#707).
/// Pominiecie jednego pliku zostawiloby indeks niezgodny z danymi. Przerwana sesja miala numer o jeden
/// mniejszy od zapisanego, wiec licznik sie nie rusza.
TEST(PlanSource, rotation_archives_whole_file_families_under_the_interrupted_session) {
  // covers: plansource.drop-stale-plan-artifacts.4~2, plansource.drop-stale-plan-artifacts.6~1
  const FamilyStore store(true);
  std::ofstream(store.counter) << "5";
  store.leave("session 4");

  ASSERT_RDB_OK(dropStalePlanArtifacts(store.plan));
  store.expectArchived(4, "session 4");
  EXPECT_EQ(contentOf(store.counter), "5");

  // Zwykly start po czystym zamknieciu: nie ma czego przenosic, wiec numery nie uciekaja.
  ASSERT_RDB_OK(dropStalePlanArtifacts(store.plan));
  EXPECT_EQ(contentOf(store.counter), "5");
}

/// Numer przerwanej sesji nie istnieje (pierwszy start z :ROTATION) albo nalezy juz do archiwum: pliki
/// dostaja numer zarezerwowany na nowo, a wczesniejsze archiwa zostaja. Zajety jest takze numer, ktory
/// licznik dopiero wyda, gdy operator skasowal jego plik.
TEST(PlanSource, rotation_never_archives_over_an_existing_archive) {
  // covers: plansource.drop-stale-plan-artifacts.6~1
  const FamilyStore store(true);
  store.leave("before rotation");
  ASSERT_RDB_OK(dropStalePlanArtifacts(store.plan));
  store.expectArchived(0, "before rotation");
  EXPECT_EQ(contentOf(store.counter), "1") << "numer 0 jest zajety, sesja dostanie nastepny";

  store.leave("second");
  ASSERT_RDB_OK(dropStalePlanArtifacts(store.plan));
  store.expectArchived(1, "second");
  EXPECT_EQ(contentOf(store.dir / "seg.old0"), "before rotation");
  EXPECT_EQ(contentOf(store.counter), "2");

  std::filesystem::remove(store.counter);
  store.leave("third");
  ASSERT_RDB_OK(dropStalePlanArtifacts(store.plan));
  store.expectArchived(2, "third");
  EXPECT_EQ(contentOf(store.dir / "seg.old0"), "before rotation");
  EXPECT_EQ(contentOf(store.dir / "seg.old1"), "second");
}

/// Licznik, ktorego nie da sie odczytac, i katalog bez prawa zapisu zatrzymuja start: pliki zostaja pod
/// dawnymi nazwami, zamiast trafic pod numer zgadniety albo w polowie do archiwum.
TEST(PlanSource, failed_archiving_is_an_error_and_keeps_the_files) {
  // covers: plansource.drop-stale-plan-artifacts.7~1
  if (::geteuid() == 0) GTEST_SKIP() << "root ignores directory permissions";
  namespace fs = std::filesystem;
  const FamilyStore store(true);
  const auto expectUntouched = [&store] {
    for (const auto &file : store.files)
      EXPECT_EQ(contentOf(store.dir / file), "kept") << file;
  };
  store.leave("kept");

  std::ofstream(store.counter) << "broken";
  EXPECT_RDB_ERROR(dropStalePlanArtifacts(store.plan), rdb::Errc::IO, "counter");
  expectUntouched();

  std::ofstream(store.counter) << "3";
  fs::permissions(store.dir, fs::perms::owner_read | fs::perms::owner_exec);
  EXPECT_RDB_ERROR(dropStalePlanArtifacts(store.plan), rdb::Errc::IO, "cannot archive");
  fs::permissions(store.dir, fs::perms::owner_all);
  expectUntouched();
}

/// `FILE` zapytania ad hoc moze wskazac plik, na ktorym dzialajacy plan wlasnie pracuje: magazyn innego
/// strumienia, jego indeks albo segment, zrodlo deklaracji, licznik sesji. Sprzatanie skasowaloby go pod
/// zywym strumieniem, wiec ma odmowic, zanim zmieni cokolwiek.
TEST(PlanSource, ad_hoc_cleanup_refuses_files_of_the_running_plan) {
  // covers: plansource.drop-stale-ad-hoc-artifacts.3~2
  namespace fs       = std::filesystem;
  const fs::path dir = "ad_hoc_owned";
  const auto refused = [&dir](const std::string &file, const std::string &reason) {
    SCOPED_TRACE(file);
    fs::remove_all(dir);
    fs::create_directories(dir / "store");
    qTree plan;
    ASSERT_EQ(parsePlanText(plan,
                            "DECLARE a INTEGER STREAM src, 1 TEXTFILE 'ad_hoc_owned/data.txt'\n"
                            "SELECT a STREAM live FROM src\n"
                            "SELECT a STREAM ring FROM src RETENTION 10 2\n"
                            "SELECT a STREAM vol FROM src STORAGE memory\n"
                            "SELECT a STREAM ah FROM src FILE '" +
                                file + "'\n")
                  .status,
              "OK");
    ASSERT_EQ(compiler(plan).compile(), "OK");
    const std::vector<std::string> kept{"data.txt",        "store/live",           "store/live.meta", "store/live.desc",
                                        "store/src.desc",  "store/ring_segment_0", "store/vol.meta",  "store/ah.desc",
                                        "store/stale_old", "store/stale_old.meta"};
    for (const auto &name : kept)
      std::ofstream(dir / name) << "live";
    std::ofstream(dir / "store/counter") << "4";
    const auto session = rdbtest::ok(PersistentCounter::create((dir / "store/counter").string()));

    for (const PersistentCounter *counter : std::initializer_list<const PersistentCounter *>{nullptr, session.get()}) {
      if (counter == nullptr && file == "counter") continue;
      EXPECT_RDB_ERROR(dropStaleAdHocArtifacts(plan, (dir / "store").string(), {"ah"}, counter), rdb::Errc::Config, reason);
      for (const auto &name : kept)
        EXPECT_EQ(contentOf(dir / name), "live") << name;
    }
  };
  refused("live", "is in use by stream 'live'");
  refused("../store/live", "is in use by stream 'live'");
  refused("live.meta", "is in use by stream 'live'");
  refused("src.desc", "is in use by stream 'src'");
  refused("../data.txt", "is in use by stream 'src'");
  refused("ring", "is in use by stream 'ring'");
  refused("vol", "is in use by stream 'vol'");
  refused("counter", "is the rotation counter");

  // Archiwum, ktore biezaca sesja 4 dopiero zapisze: koniec sesji nadpisalby zrodlo dzialajacego planu (#740).
  {
    qTree plan;
    ASSERT_EQ(parsePlanText(plan,
                            "DECLARE a INTEGER STREAM src, 1 TEXTFILE 'ad_hoc_owned/store/ah.old4'\n"
                            "SELECT a STREAM ah FROM src\n")
                  .status,
              "OK");
    ASSERT_EQ(compiler(plan).compile(), "OK");
    std::ofstream(dir / "store/ah") << "live";
    std::ofstream(dir / "store/counter") << "4";
    const auto session = rdbtest::ok(PersistentCounter::create((dir / "store/counter").string()));
    EXPECT_RDB_ERROR(dropStaleAdHocArtifacts(plan, (dir / "store").string(), {"ah"}, session.get()), rdb::Errc::Config,
                     "is named like a rotation archive of stream 'ah'");
    EXPECT_EQ(contentOf(dir / "store/ah"), "live");
  }

  // Pusta lista to brak nowych strumieni, a nie caly plan: zadnej odmowy i zadnego sprzatania.
  qTree running;
  ASSERT_EQ(parsePlanText(running,
                          "DECLARE a INTEGER STREAM src, 1 TEXTFILE 'ad_hoc_owned/data.txt'\n"
                          "SELECT a STREAM live FROM src FILE '../data.txt'\n")
                .status,
            "OK");
  EXPECT_RDB_OK(dropStaleAdHocArtifacts(running, (dir / "store").string(), {}, nullptr));
  EXPECT_EQ(contentOf(dir / "data.txt"), "live");
  fs::remove_all(dir);
}

/// Strumien ad hoc nie nalezy do planu, wiec start jego plikow nie sprzata. Bez licznika sesji znikaja
/// jak przy starcie planu, z licznikiem ida do archiwum przerwanej sesji, a numer biezacej sie nie
/// zmienia. Wezly spoza listy to strumienie, ktore plan wlasnie pisze - nie wolno ich dotknac.
TEST(PlanSource, ad_hoc_cleanup_follows_the_start_rule_for_the_listed_nodes_only) {
  // covers: plansource.drop-stale-ad-hoc-artifacts.1~1, plansource.drop-stale-ad-hoc-artifacts.2~1
  const FamilyStore store(false);
  const auto exists = [&store](const std::string &file) { return std::filesystem::exists(store.dir / file); };

  store.leave("stale");
  std::ofstream(store.dir / "src.desc") << "declaration";
  ASSERT_RDB_OK(dropStaleAdHocArtifacts(store.plan, store.dir.string(), {"seg", "src"}, nullptr));
  for (const auto &file : store.files)
    EXPECT_EQ(exists(file), !file.starts_with("seg")) << file;
  EXPECT_TRUE(exists("src.desc"));

  std::ofstream(store.counter) << "7";
  const auto session = rdbtest::ok(PersistentCounter::create(store.counter.string()));
  store.leave("session 6");
  ASSERT_RDB_OK(dropStaleAdHocArtifacts(store.plan, store.dir.string(), {"seg"}, session.get()));
  EXPECT_EQ(contentOf(store.dir / "seg.old6"), "session 6");
  EXPECT_TRUE(exists("seg.desc"));
  EXPECT_FALSE(exists("seg"));
  EXPECT_TRUE(exists("named.dat"));
  EXPECT_EQ(contentOf(store.counter), "8");

  // Numer 6 zajety: osobny numer za biezaca sesja, ktora zostaje przy swoim.
  std::ofstream(store.dir / "seg") << "unknown session";
  ASSERT_RDB_OK(dropStaleAdHocArtifacts(store.plan, store.dir.string(), {"seg"}, session.get()));
  EXPECT_EQ(contentOf(store.dir / "seg.old6"), "session 6");
  EXPECT_EQ(contentOf(store.dir / "seg.old8"), "unknown session");
  EXPECT_EQ(session->getCount(), 7);
  EXPECT_EQ(contentOf(store.counter), "9");
}

/// P5: pliki, ktore :ROTATION zachowa, musza miec konfiguracje z planu. TYPE i RETENTION z zachowanego
/// .desc wygrywaja w magazynie, a zmiana pojemnosci przy starych segmentach przestawilaby adresowanie
/// rekordow - wiec rozjazd jest odmowa z obiema konfiguracjami, zanim cokolwiek zostanie zmienione.
TEST(PlanSource, rotation_refuses_kept_files_written_with_another_configuration) {
  // covers: plansource.check-kept-stores.1~1, plansource.check-kept-stores.5~1, plansource.check-kept-stores.6~1
  // covers: plansource.check-kept-stores.7~1
  namespace fs       = std::filesystem;
  const fs::path dir = "kept_store";
  fs::remove_all(dir);
  fs::create_directory(dir);

  const auto check = [&dir](const std::string &keptDesc, bool rotation) {
    qTree plan;
    EXPECT_EQ(parsePlanText(plan, std::string(rotation ? "ROTATION 'kept_counter.txt'\n" : "") +
                                      "STORAGE 'kept_store'\n"
                                      "DECLARE a INTEGER STREAM src, 1 FILE 'data.txt'\n"
                                      "SELECT a+1 STREAM seg FROM src RETENTION 5 2 STORAGE DIRECT\n"
                                      "SELECT a+2 STREAM vol FROM src VOLATILE\n")
                  .status,
              "OK");
    compiler cm(plan);
    EXPECT_EQ(cm.compile(), "OK");
    std::ofstream(dir / "seg.desc") << keptDesc;
    std::ofstream(dir / "vol.desc") << "{ INTEGER vol_0 RETMEMORY 1 TYPE MEMORY }";
    return checkKeptStores(plan, {}).message;
  };

  EXPECT_EQ(check("{ INTEGER seg_0 RETENTION 5 2 }", true), "");
  EXPECT_EQ(check("{ INTEGER seg_0 RETENTION 5 2 TYPE DIRECT }", true), "");
  EXPECT_EQ(check("{ INTEGER seg_0 RETENTION 5 3 }", true),
            "Stream 'seg' keeps its files under ROTATION, but kept_store/seg.desc was written with STORAGE DIRECT RETENTION 5 3 "
            "and the plan asks for STORAGE DIRECT RETENTION 5 2: put STORAGE DIRECT RETENTION 5 3 back in the plan, or remove "
            "the stream's files to start it afresh");
  EXPECT_TRUE(check("{ INTEGER seg_0 }", true).contains("written with STORAGE DIRECT without RETENTION")) << "no retention";
  EXPECT_TRUE(
      check("{ INTEGER seg_0 RETMEMORY 5 TYPE DEFAULT }", true).contains("written with STORAGE DEFAULT without RETENTION"))
      << ".desc sprzed D7";
  EXPECT_TRUE(check("{\n INTEGER }\n", true).contains("Fail: line 2:9"));
  // Bez rotacji pliki i tak znikaja przy starcie, wiec nie ma czego porownywac.
  EXPECT_EQ(check("{ INTEGER seg_0 RETENTION 5 3 }", false), "");

  fs::remove_all(dir);
}

TEST(PlanSource, invalid_declared_descriptor_is_rejected_before_plan_activation) {
  // covers: plansource.check-descriptor-files.2~1
  namespace fs       = std::filesystem;
  const fs::path dir = "bad_declared_descriptor";
  fs::remove_all(dir);
  fs::create_directory(dir);

  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "STORAGE 'bad_declared_descriptor'\n"
                          "DECLARE a INTEGER STREAM src, 1 FILE 'data.txt'\n")
                .status,
            "OK");
  compiler cm(plan);
  ASSERT_EQ(cm.compile(), "OK");

  std::ofstream(dir / "src.desc") << "{\n INTEGER }\n";
  const std::string error = checkDescriptorFiles(plan, {}).message;
  EXPECT_TRUE(error.contains("src.desc")) << error;
  EXPECT_TRUE(error.contains("Fail: line 2:9")) << error;

  fs::remove_all(dir);
}

// Wstepne sprawdzenie ma dawac ten sam werdykt co storage::attachDescriptor -> verifyDescriptorMatch
// (plan == plik). Descriptor::operator== jest asymetryczny: odwrocony kierunek odrzucal plan, ktory
// silnik przyjmuje, i przepuszczal taki, na ktorym silnik konczyl sie FatalError-em.
TEST(PlanSource, declared_descriptor_check_uses_the_runtime_direction) {
  // covers: plansource.check-descriptor-files.5~2
  namespace fs       = std::filesystem;
  const fs::path dir = "declared_descriptor_direction";
  fs::remove_all(dir);
  fs::create_directory(dir);

  const auto check = [&](const std::string &plannedType, const std::string &keptType) {
    qTree plan;
    EXPECT_EQ(parsePlanText(
                  plan, "STORAGE 'declared_descriptor_direction'\nDECLARE a " + plannedType + " STREAM src, 1 FILE 'data.txt'\n")
                  .status,
              "OK");
    compiler cm(plan);
    EXPECT_EQ(cm.compile(), "OK");
    std::ofstream(dir / "src.desc") << "{ " + keptType + " a REF \"data.txt\" TYPE TEXTSOURCE }\n";
    return checkDescriptorFiles(plan, {}).message;
  };

  EXPECT_TRUE(check("INTEGER", "DOUBLE").contains("descriptor schema mismatch")) << "silnik konczy sie FatalError-em";
  EXPECT_EQ(check("DOUBLE", "INTEGER"), "") << "silnik przyjmuje ten plan";

  fs::remove_all(dir);
}

namespace {

/// Wynik `call` albo przerwanie procesu testu, gdy nie wroci w 5 s. Kontrola rodzaju pliku nie moze
/// otwierac sciezki: open() na FIFO bez pisarza wisi, a wiszacego watku nie da sie zakonczyc inaczej.
template <typename F>
auto withinFiveSeconds(F call) {
  auto pending = std::async(std::launch::async, std::move(call));
  if (pending.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
    std::cerr << "call blocked for 5 s - a FIFO without a writer was opened\n";
    std::_Exit(EXIT_FAILURE);
  }
  return pending.get();
}

}  // namespace

// Rodzaj pliku pod sciezka deklaracji (#346): BINFILE i TEXTFILE - plik zwykly, DEVICE - urzadzenie
// znakowe albo FIFO. Brak pliku jest odmowa K4 przed budowa modelu (#488).
TEST(PlanSource, declared_source_kind_is_checked_without_opening_the_path) {
  // covers: plansource.check-declared-sources.1~1, plansource.check-declared-sources.3~2, plansource.check-declared-sources.4~1
  // covers: plansource.check-declared-sources.5~1, plansource.check-declared-sources.6~1
  namespace fs       = std::filesystem;
  const fs::path dir = "declared_source_kind";
  fs::remove_all(dir);
  fs::create_directory(dir);
  const std::string fifo    = (dir / "feed.fifo").string();
  const std::string regular = (dir / "values.dat").string();
  ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
  std::ofstream(regular) << "1\n";

  const auto check = [](const std::string &declaration) {
    qTree plan;
    EXPECT_EQ(parsePlanText(plan, "DECLARE a INTEGER STREAM src, 1 " + declaration + "\n").status, "OK") << declaration;
    return withinFiveSeconds([&plan] { return checkDeclaredSources(plan).message; });
  };

  EXPECT_EQ(check("BINFILE '" + fifo + "'"), "stream 'src': BINFILE '" + fifo + "' is a FIFO, not a regular file");
  EXPECT_EQ(check("TEXTFILE '" + fifo + "'"), "stream 'src': TEXTFILE '" + fifo + "' is a FIFO, not a regular file");
  EXPECT_EQ(check("BINFILE '/dev/null'"), "stream 'src': BINFILE '/dev/null' is a character device, not a regular file");
  EXPECT_EQ(check("TEXTFILE '/dev/null'"), "stream 'src': TEXTFILE '/dev/null' is a character device, not a regular file");
  EXPECT_EQ(check("BINFILE '" + dir.string() + "'"),
            "stream 'src': BINFILE '" + dir.string() + "' is a directory, not a regular file");
  EXPECT_EQ(check("DEVICE '" + regular + "'"),
            "stream 'src': DEVICE '" + regular + "' is a regular file, not a character device or FIFO");

  EXPECT_EQ(check("DEVICE '" + fifo + "'"), "");
  EXPECT_EQ(check("DEVICE '/dev/null'"), "");
  EXPECT_EQ(check("BINFILE '" + regular + "'"), "");
  EXPECT_EQ(check("TEXTFILE '" + regular + "'"), "");
  EXPECT_TRUE(check("BINFILE '" + (dir / "missing.bin").string() + "'").contains("source file does not exist"));

  // Forma przestarzala: odmowa mowi, co wybrala regula i jakie slowo pasuje do pliku.
  EXPECT_EQ(check("FILE '" + fifo + "'"), "stream 'src': BINFILE '" + fifo +
                                              "' is a FIFO, not a regular file (deprecated FILE resolved this path as "
                                              "BINFILE; declare it with DEVICE)");

  // Ad-hoc sprawdza tylko nowo dodawane strumienie.
  qTree plan;
  ASSERT_EQ(parsePlanText(plan, "DECLARE a INTEGER STREAM bad, 1 BINFILE '" + fifo +
                                    "'\nDECLARE a INTEGER STREAM good, 1 BINFILE '" + regular + "'\n")
                .status,
            "OK");
  EXPECT_EQ(checkDeclaredSources(plan, {"good"}).message, "");
  EXPECT_NE(checkDeclaredSources(plan).message, "");

  // Strumien zasilany przez host (#718): sciezka z planu nikogo nie obchodzi.
  for (auto &q : plan)
    q.kind = sourceKind::host;
  EXPECT_EQ(checkDeclaredSources(plan).message, "");

  fs::remove_all(dir);
}

// Magazyn bierze TYPE i REF deklaracji z wczytanego `.desc`, a Descriptor::operator== porownuje
// tylko sloty danych. Do #346 plan wskazujacy `w.txt` czytal wiec po cichu `v.txt` sprzed zmiany.
// Jedyny przepuszczany rozjazd to dawny TYPE DEVICE zwyklego pliku binarnego - ten `.desc`
// zastepuje start.
TEST(PlanSource, declared_descriptor_must_match_the_source_kind_and_path) {
  // covers: plansource.drop-stale-plan-artifacts.2~1, plansource.check-descriptor-files.7~1
  namespace fs       = std::filesystem;
  const fs::path dir = "declared_descriptor_kind";
  fs::remove_all(dir);
  fs::create_directory(dir);
  const fs::path descFile = dir / "src.desc";

  const auto plan = [](const std::string &declaration) {
    qTree retVal;
    EXPECT_EQ(parsePlanText(retVal, "STORAGE 'declared_descriptor_kind'\nDECLARE a INTEGER STREAM src, 1 " + declaration + "\n")
                  .status,
              "OK");
    return retVal;
  };
  const auto keep = [&](const std::string &ref, const std::string &type) {
    std::ofstream(descFile) << "{ INTEGER a REF \"" + ref + "\" TYPE " + type + " }\n";
  };

  // Dawny zapis: przepuszczony i zastapiony przy starcie.
  keep("rec.bin", "DEVICE");
  qTree legacy = plan("FILE 'rec.bin'");
  EXPECT_EQ(checkDescriptorFiles(legacy, {}).message, "");
  ASSERT_RDB_OK(dropStalePlanArtifacts(legacy));
  EXPECT_FALSE(fs::exists(descFile));

  // Ten sam dawny zapis, ale plan czyta plik jako tekst - to juz inne zrodlo.
  keep("rec.bin", "DEVICE");
  qTree text = plan("TEXTFILE 'rec.bin'");
  EXPECT_EQ(checkDescriptorFiles(text, {}).message,
            "stream 'src': " + descFile.string() +
                " was written for TYPE DEVICE and the plan declares TYPE TEXTSOURCE; remove " + descFile.string() +
                " to start the stream afresh");
  ASSERT_RDB_OK(dropStalePlanArtifacts(text));
  EXPECT_TRUE(fs::exists(descFile)) << "start nie kasuje .desc, ktory nie jest dawnym zapisem BINFILE";

  // Dawny TYPE DEVICE dla innej sciezki nie jest dawnym zapisem tego strumienia.
  keep("old.bin", "DEVICE");
  qTree moved = plan("FILE 'rec.bin'");
  EXPECT_TRUE(
      checkDescriptorFiles(moved, {}).message.contains("was written for TYPE DEVICE and the plan declares TYPE BINFILE"));

  // Zmiana sciezki przy tym samym rodzaju.
  keep("v.txt", "TEXTSOURCE");
  qTree path = plan("FILE 'w.txt'");
  EXPECT_EQ(checkDescriptorFiles(path, {}).message, "stream 'src': " + descFile.string() +
                                                        " was written for source 'v.txt' and the plan reads 'w.txt'; remove " +
                                                        descFile.string() + " to start the stream afresh");

  // Urzadzenie bylo DEVICE przed zmiana i zostaje nim - `.desc` pasuje i zostaje.
  keep("/dev/urandom", "DEVICE");
  qTree device = plan("FILE '/dev/urandom'");
  EXPECT_EQ(checkDescriptorFiles(device, {}).message, "");
  ASSERT_RDB_OK(dropStalePlanArtifacts(device));
  EXPECT_TRUE(fs::exists(descFile));

  fs::remove_all(dir);
}

// Ad-hoc sprawdza tylko nowo dodawane strumienie (#278): niezgodny `.desc` strumienia spoza listy
// nie blokuje importu, a dodawanego - tak, tym samym komunikatem co przy starcie.
TEST(PlanSource, descriptor_check_can_be_limited_to_named_streams) {
  // covers: plansource.check-descriptor-files.1~2, plansource.check-descriptor-files.8~1
  namespace fs       = std::filesystem;
  const fs::path dir = "descriptor_check_names";
  fs::remove_all(dir);
  fs::create_directory(dir);
  std::ofstream(dir / "moved.desc") << "{ INTEGER a REF \"foreign.txt\" TYPE TEXTSOURCE }\n";

  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "STORAGE 'descriptor_check_names'\n"
                          "DECLARE a INTEGER STREAM moved, 1 TEXTFILE 'planned.txt'\n"
                          "DECLARE a INTEGER STREAM fresh, 1 TEXTFILE 'fresh.txt'\n")
                .status,
            "OK");

  const std::string refusal =
      "stream 'moved': descriptor_check_names/moved.desc was written for source 'foreign.txt' and "
      "the plan reads 'planned.txt'; remove descriptor_check_names/moved.desc to start the stream "
      "afresh";
  EXPECT_EQ(checkDescriptorFiles(plan, {}, {"fresh"}).message, "");
  EXPECT_EQ(checkDescriptorFiles(plan, {}, {"fresh", "moved"}).message, refusal);
  EXPECT_EQ(checkDescriptorFiles(plan, {}).message, refusal);

  fs::remove_all(dir);
}

// Plan nie daje SELECT-owi REF, a magazyn wzialby go z zachowanego `.desc` i przeniosl zapis wyniku
// w dowolne miejsce (#278). Pod :ROTATION, gdy pliki zostaja, jest to odmowa przed startem. Bez
// rotacji start i tak kasuje `.desc` wezla.
TEST(PlanSource, kept_select_descriptor_must_not_move_the_data_file) {
  // covers: plansource.check-descriptor-files.1~2, plansource.check-descriptor-files.6~1
  namespace fs       = std::filesystem;
  const fs::path dir = "kept_select_ref";
  fs::remove_all(dir);
  fs::create_directory(dir);

  const auto check = [&dir](const std::string &keptDesc, bool rotation) {
    qTree plan;
    EXPECT_EQ(parsePlanText(plan, std::string(rotation ? "ROTATION 'kept_select_ref_counter.txt'\n" : "") +
                                      "STORAGE 'kept_select_ref'\n"
                                      "DECLARE a INTEGER STREAM src, 1 FILE 'data.txt'\n"
                                      "SELECT a+1 STREAM out FROM src\n")
                  .status,
              "OK");
    compiler cm(plan);
    EXPECT_EQ(cm.compile(), "OK");
    std::ofstream(dir / "out.desc") << keptDesc;
    return checkDescriptorFiles(plan, {}).message;
  };

  EXPECT_EQ(check("{ INTEGER out_0 }", true), "");
  EXPECT_EQ(check("{ INTEGER out_0 REF \"../../etc/rdb\" }", true),
            "stream 'out': kept_select_ref/out.desc moves the stream's data file to '../../etc/rdb', which the plan does "
            "not do; remove kept_select_ref/out.desc to start the stream afresh");
  EXPECT_EQ(check("{ INTEGER out_0 REF \"../../etc/rdb\" }", false), "");

  fs::remove_all(dir);
}

// Rekord wyniku ma uklad z zachowanego `.desc`, a wartosci licza programy planu, wiec pola musza byc te same. Do
// 0.1.16 szerszy typ w planie przechodzil przez kontrole: INTEGER na miejscu BYTE i tablica zamiast osobnych pol
// konczyly proces na pierwszym rekordzie, a dluzszy STRING byl po cichu ucinany do starej dlugosci (#707).
TEST(PlanSource, kept_select_descriptor_must_have_the_planned_fields) {
  // covers: plansource.check-descriptor-files.5~2
  namespace fs       = std::filesystem;
  const fs::path dir = "kept_select_fields";
  fs::remove_all(dir);
  fs::create_directory(dir);

  const auto check = [&dir](const std::string &type, const std::string &keptDesc) {
    qTree plan;
    EXPECT_EQ(parsePlanText(plan, "ROTATION 'kept_select_fields_counter.txt'\nSTORAGE 'kept_select_fields'\nDECLARE a " + type +
                                      " STREAM src, 1 TEXTFILE 'data.txt'\nSELECT * STREAM out FROM src\n")
                  .status,
              "OK");
    compiler cm(plan);
    EXPECT_EQ(cm.compile(), "OK");
    std::ofstream(dir / "out.desc") << keptDesc;
    return checkDescriptorFiles(plan, {}).message;
  };
  const std::string refusal = "storage: descriptor schema mismatch in 'kept_select_fields/out.desc'";

  EXPECT_EQ(check("INTEGER", "{ INTEGER other_name }"), "");
  EXPECT_EQ(check("INTEGER", "{ BYTE out_0 }"), refusal);
  EXPECT_EQ(check("DOUBLE", "{ INTEGER out_0 }"), refusal);
  EXPECT_EQ(check("BYTE", "{ INTEGER out_0 }"), refusal);
  EXPECT_EQ(check("STRING[8]", "{ STRING out_0[8] }"), "");
  EXPECT_EQ(check("STRING[8]", "{ STRING out_0[4] }"), refusal);
  EXPECT_EQ(check("INTEGER[3]", "{ INTEGER out_0 INTEGER out_1 INTEGER out_2 }"), "");
  EXPECT_EQ(check("INTEGER[3]", "{ INTEGER out_0[3] }"), refusal);
  EXPECT_EQ(check("INTEGER[3]", "{ INTEGER out_0 INTEGER out_1[2] }"), refusal);

  fs::remove_all(dir);
}

// Ostrzezenia o formie przestarzalej ida w kolejnosci wierszy planu, choc kompilator sortuje
// wezly po interwale. Wiersz to pierwszy wiersz instrukcji takze przy kontynuacji `\`.
TEST(PlanSource, deprecated_file_warnings_follow_the_plan_lines) {
  // covers: plansource.deprecated-file-warnings.1~1, plansource.deprecated-file-warnings.2~1
  // covers: plansource.deprecated-file-warnings.3~1
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "DECLARE a INTEGER STREAM slow, 2 FILE 'a.txt'\n"
                          "# komentarz\n"
                          "DECLARE b BYTE STREAM fast, 1/10 \\\n"
                          "  FILE '/dev/urandom'\n"
                          "DECLARE c INTEGER STREAM fresh, 1 BINFILE 'c.bin'\n"
                          "SELECT slow[0] STREAM out FROM slow\n")
                .status,
            "OK");
  compiler cm(plan);
  ASSERT_EQ(cm.compile(), "OK");

  EXPECT_EQ(deprecatedFileWarnings(plan),
            (std::vector<std::string>{"line 1: DECLARE slow: FILE 'a.txt' is deprecated, resolved as TEXTFILE",
                                      "line 3: DECLARE fast: FILE '/dev/urandom' is deprecated, resolved as DEVICE"}));
  EXPECT_EQ(deprecatedFileWarnings(plan, {"fast", "fresh"}),
            (std::vector<std::string>{"line 3: DECLARE fast: FILE '/dev/urandom' is deprecated, resolved as DEVICE"}));
}

// TIMEOUT dluzszy od interwalu przekracza slot (#347). Liczy sie termin EFEKTYWNY: jawna klauzula,
// a bez niej `[sources] timeout_s`; jawne `TIMEOUT 0` wylacza wartosc z konfiguracji. Termin rowny
// interwalowi jeszcze miesci sie w slocie.
TEST(PlanSource, device_timeout_warnings_use_the_effective_timeout) {
  // covers: plansource.device-timeout-warnings.1~1, plansource.device-timeout-warnings.3~1
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "DECLARE a BYTE STREAM late, 1/10 DEVICE '/dev/zero' TIMEOUT 0.5\n"
                          "DECLARE b BYTE STREAM ontime, 1 DEVICE '/dev/zero' TIMEOUT 1\n"
                          "DECLARE c BYTE STREAM inherit, 1/10 DEVICE '/dev/zero'\n"
                          "DECLARE d BYTE STREAM zeroed, 1/10 DEVICE '/dev/zero' TIMEOUT 0\n"
                          "DECLARE e BYTE STREAM recorded, 1/10 BINFILE 'e.bin'\n"
                          "SELECT late[0] STREAM out FROM late\n")
                .status,
            "OK");
  compiler cm(plan);
  ASSERT_EQ(cm.compile(), "OK");

  const std::string late =
      "line 1: DECLARE late: TIMEOUT 0.5 s (RQL) is longer than the interval 0.1 s; waiting overruns the slot";
  const std::string inherit =
      "line 3: DECLARE inherit: TIMEOUT 0.2 s (config) is longer than the interval 0.1 s; waiting overruns the slot";
  EXPECT_EQ(deviceTimeoutWarnings(plan, std::nullopt), (std::vector<std::string>{late}));
  EXPECT_EQ(deviceTimeoutWarnings(plan, 0.2), (std::vector<std::string>{late, inherit}));
  EXPECT_EQ(deviceTimeoutWarnings(plan, 0.2, {"inherit", "zeroed"}), (std::vector<std::string>{inherit}));
  EXPECT_EQ(deviceTimeoutWarnings(plan, 0.1, {"inherit"}), (std::vector<std::string>{}));
}

// K2 katalogu dotyczy takze MEMORY, ktore nadal zapisuje .desc. Pusty plan pozostaje idle.
TEST(PlanSource, storage_directory_refusal_precedes_all_storage_operations) {
  // covers: plansource.check-storage-directory.1~1, plansource.check-storage-directory.2~1
  // covers: plansource.check-storage-directory.3~1, plansource.check-storage-directory.4~1, plansource.check-plan-storage.1~2
  namespace fs       = std::filesystem;
  const fs::path dir = "preflight_directory";
  fs::remove_all(dir);
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "STORAGE 'preflight_directory/'\n"
                          "DECLARE a DOUBLE STREAM src, 1 TEXTFILE 'preflight_directory_input.txt'\n"
                          "SELECT a STREAM out FROM src VOLATILE\n")
                .status,
            "OK");
  compiler cm(plan);
  ASSERT_EQ(cm.compile(), "OK");
  const auto missing = checkPlanStorage(plan, {});
  EXPECT_EQ(missing.cls, rdb::ErrorClass::Plan);
  EXPECT_EQ(missing.err, ENOENT);
  EXPECT_TRUE(missing.message.contains("does not exist"));
  EXPECT_FALSE(fs::exists(dir));
  std::ofstream(dir) << "not a directory";
  const auto wrongKind = checkPlanStorage(plan, {});
  EXPECT_EQ(wrongKind.cls, rdb::ErrorClass::Plan);
  EXPECT_EQ(wrongKind.err, ENOTDIR);
  EXPECT_TRUE(wrongKind.message.contains("not a directory"));
  fs::remove(dir);
  fs::create_directory(dir);
  std::ofstream("preflight_directory_input.txt") << "1\n";
  EXPECT_TRUE(checkPlanStorage(plan, {}).message.empty());
  EXPECT_TRUE(fs::is_empty(dir)) << "preflight nie tworzy artefaktow";
  fs::remove(dir);
  fs::remove("preflight_directory_input.txt");
  qTree idle;
  EXPECT_TRUE(checkStorageDirectory(idle, dir.string()).message.empty());
}

TEST(PlanSource, output_preflight_distinguishes_plan_and_environment_without_creating_files) {
  // covers: plansource.check-output-files-openable.4~1, plansource.check-output-files-openable.5~1
  // covers: plansource.check-output-files-openable.6~1
  namespace fs       = std::filesystem;
  const fs::path dir = "preflight_output";
  fs::remove_all(dir);
  fs::create_directory(dir);
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "STORAGE 'preflight_output'\n"
                          "DECLARE a DOUBLE STREAM src, 1 TEXTFILE 'data.txt'\n"
                          "SELECT a STREAM out FROM src FILE 'nested/result' STORAGE DIRECT\n")
                .status,
            "OK");
  compiler cm(plan);
  ASSERT_EQ(cm.compile(), "OK");
  const auto missingParent = checkOutputFilesOpenable(plan, {});
  EXPECT_EQ(missingParent.cls, rdb::ErrorClass::Plan);
  EXPECT_EQ(missingParent.err, ENOENT);
  fs::create_directory(dir / "nested");
  EXPECT_TRUE(checkOutputFilesOpenable(plan, {}).message.empty());
  EXPECT_FALSE(fs::exists(dir / "nested/result"));
  fs::create_directory(dir / "nested/result");
  const auto directory = checkOutputFilesOpenable(plan, {});
  EXPECT_EQ(directory.cls, rdb::ErrorClass::Plan);
  EXPECT_EQ(directory.err, EISDIR);
  fs::remove(dir / "nested/result");
  std::ofstream(dir / "target") << "untouched";
  fs::create_symlink("../target", dir / "nested/result");
  const auto linked = checkOutputFilesOpenable(plan, {});
  EXPECT_EQ(linked.cls, rdb::ErrorClass::Environment);
  EXPECT_EQ(linked.err, ELOOP);
  EXPECT_FALSE(linked.message.empty());
  fs::remove_all(dir);
}

// Zastany .desc nowego wyniku ad hoc liczy sie tylko wtedy, gdy import zachowa pliki: pod ROTATION i poza
// MEMORY. W pozostalych przypadkach import je kasuje, tak samo jak start planu, wiec niczego nie przesadzaja.
// Do 0.1.16 import zachowywal pliki, wiec niezgodny .desc byl odmowa takze bez ROTATION (#473, #707).
TEST(PlanSource, adhoc_checks_only_the_kept_descriptors_of_the_new_streams) {
  // covers: plansource.check-descriptor-files.1~2, plansource.check-descriptor-files.5~2, plansource.check-plan-storage.1~2
  namespace fs       = std::filesystem;
  const fs::path dir = "preflight_adhoc_descriptor";
  fs::remove_all(dir);
  fs::create_directory(dir);
  std::ofstream(dir / "input.txt") << "1\n";
  for (const std::string name : {"disk", "mem"})
    std::ofstream(dir / (name + ".desc")) << "{ STRING v[32] }";
  for (const bool rotation : {false, true}) {
    qTree plan;
    ASSERT_EQ(parsePlanText(plan, std::string(rotation ? "ROTATION 'preflight_adhoc_descriptor/counter'\n" : "") +
                                      "STORAGE 'preflight_adhoc_descriptor'\n"
                                      "DECLARE a DOUBLE STREAM src, 1 TEXTFILE 'preflight_adhoc_descriptor/input.txt'\n"
                                      "SELECT a STREAM disk FROM src\n"
                                      "SELECT a STREAM mem FROM src VOLATILE\n"
                                      "SELECT a STREAM fresh FROM src\n")
                  .status,
              "OK");
    compiler cm(plan);
    ASSERT_EQ(cm.compile(), "OK");
    const std::string kept = rotation ? "storage: descriptor schema mismatch in 'preflight_adhoc_descriptor/disk.desc'" : "";
    EXPECT_EQ(checkPlanStorage(plan, {}, {"disk"}).message, kept);
    EXPECT_EQ(checkPlanStorage(plan, {}).message, kept) << "ta sama regula przy starcie";
    EXPECT_EQ(checkPlanStorage(plan, {}, {"mem"}).message, "");
    EXPECT_EQ(checkPlanStorage(plan, {}, {"fresh"}).message, "") << "strumien spoza listy nie jest badany";
  }
  fs::remove_all(dir);
}

TEST(PlanSource, text_source_refuses_a_kept_rational_even_when_its_schema_fits_double) {
  // covers: plansource.check-descriptor-files.4~1
  namespace fs       = std::filesystem;
  const fs::path dir = "preflight_text_fields";
  fs::remove_all(dir);
  fs::create_directory(dir);
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "STORAGE 'preflight_text_fields'\n"
                          "DECLARE a DOUBLE STREAM src, 1 TEXTFILE 'data.txt'\n")
                .status,
            "OK");
  compiler cm(plan);
  ASSERT_EQ(cm.compile(), "OK");
  std::ofstream(dir / "src.desc") << "{ RATIONAL a REF \"data.txt\" TYPE TEXTSOURCE }";
  const auto refusal = checkPlanStorage(plan, {});
  EXPECT_EQ(refusal.cls, rdb::ErrorClass::Plan);
  EXPECT_EQ(refusal.err, 0);
  EXPECT_TRUE(refusal.message.contains("unsupported field type RATIONAL")) << refusal.message;
  EXPECT_TRUE(checkPlanStorage(plan, {}, {"src"}).message.contains("unsupported field type"));
  fs::remove_all(dir);
}

// Polityka startu jednostki: odmowa K2 czysci plik planu bez zatrzasku FatalError (#473).
TEST(PlanSource, missing_storage_is_a_service_plan_refusal_without_the_fatal_latch) {
  namespace fs        = std::filesystem;
  const fs::path file = "preflight_service_plan.rql";
  const fs::path dir  = "preflight_service_missing";
  fs::remove_all(dir);
  const std::string text =
      "STORAGE 'preflight_service_missing'\n"
      "DECLARE a INTEGER STREAM src, 1 TEXTFILE 'data.txt'\n";
  std::ofstream(file) << text;
  qTree plan;
  ASSERT_EQ(parsePlanText(plan, text).status, "OK");
  const auto refusal = checkPlanStorage(plan, {});
  ASSERT_FALSE(refusal.message.empty());
  EXPECT_EQ(refusal.cls, rdb::ErrorClass::Plan);
  EXPECT_FALSE(fatalErrorRaised.load());
  EXPECT_TRUE(servicecontrol::dropRefusedPlan("xretractor.service", file.string()));
  EXPECT_EQ(fs::file_size(file), 0U);
  EXPECT_FALSE(fatalErrorRaised.load());
  fs::remove(file);
}

// Blad skladni wskazuje wiersz PLIKU i sam plik: parsePlanText podaje parserowi numer pierwszego
// wiersza instrukcji i nazwe zrodla. Udane instrukcje sprzed bledu trafiaja na liste z trescia.
TEST(PlanSource, syntax_error_names_the_file_line_and_keeps_earlier_statements) {
  // covers: rqlparser.parser-rql-string.7~1, plansource.parse-plan-text.1~1, plansource.parse-plan-text.2~2
  // covers: plansource.parse-plan-text.3~1
  qTree plan;
  LogCapture log;
  testing::internal::CaptureStderr();
  const PlanSource loaded = parsePlanText(plan,
                                          "DECLARE a INTEGER STREAM src, 1 TEXTFILE 'data.txt'\n"
                                          "# komentarz\n"
                                          "SELECT a+1 \\\n"
                                          "  STREAM dst FROM src\n"
                                          "SELECT ((( STREAM broken FROM src\n",
                                          "plan.rql");
  testing::internal::GetCapturedStderr();

  EXPECT_TRUE(loaded.status.starts_with("line 5:")) << loaded.status;
  EXPECT_TRUE(log.text().contains("Parser: plan.rql: line 5:")) << log.text();
  EXPECT_EQ(loaded.lines,
            (std::vector<std::pair<std::string, std::string>>{{"src", "DECLARE a INTEGER STREAM src, 1 TEXTFILE 'data.txt'"},
                                                              {"dst", "SELECT a+1    STREAM dst FROM src"}}));
  EXPECT_TRUE(plan.exists("dst"));
  EXPECT_FALSE(plan.exists("broken"));
}

// Bez :STORAGE rodziny leza w katalogu roboczym: katalog domyslny konfiguracji dopisuje do planu
// wolajacy. Instancje generatora sa wezlami planu jak kazde inne. `.desc` deklaracji, ktorego nie
// da sie wczytac, zostaje - odmowe z przyczyna da kontrola przy otwarciu magazynu.
TEST(PlanSource, start_drops_generator_instances_in_the_working_directory) {
  // covers: plansource.drop-stale-plan-artifacts.1~1, plansource.drop-stale-plan-artifacts.2~1
  // covers: plansource.drop-stale-plan-artifacts.3~1
  namespace fs = std::filesystem;
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "DECLARE a INTEGER STREAM gen_src, 1 TEXTFILE 'data.txt'\n"
                          "SELECT gen_src[0]+$ STREAM gen_cell[2] FROM gen_src\n")
                .status,
            "OK");
  compiler cm(plan);
  ASSERT_EQ(cm.compile(), "OK");
  std::vector<std::string> instances;
  for (const auto &q : plan)
    if (q.id.starts_with("gen_cell")) instances.push_back(q.id);
  ASSERT_EQ(instances.size(), 2U);
  for (const auto &id : instances)
    for (const std::string suffix : {"", ".desc", ".meta"})
      std::ofstream(id + suffix) << "stale";
  std::ofstream("gen_src.desc") << "{\n INTEGER }\n";

  ASSERT_RDB_OK(dropStalePlanArtifacts(plan));

  for (const auto &id : instances)
    for (const std::string suffix : {"", ".desc", ".meta"})
      EXPECT_FALSE(fs::exists(id + suffix)) << id + suffix;
  EXPECT_TRUE(fs::exists("gen_src.desc"));
  fs::remove("gen_src.desc");
}

// Sprzatanie nie zatrzymuje sie na bledzie: plik, ktorego nie da sie usunac, zostaje, a katalog,
// ktorego nie da sie czytac, konczy tylko szukanie segmentow. Rodzina dalszego wezla znika.
// Nazwy strumieni ida tu w kolejnosci alfabetu, bo wezly o rownym interwale uklada nazwa (#280):
// rodzina do usuniecia musi stac w planie za wezlami z bledami, inaczej test niczego nie dowodzi.
TEST(PlanSource, cleanup_errors_leave_files_but_do_not_stop_the_start) {
  // covers: plansource.drop-stale-plan-artifacts.5~1
  if (::geteuid() == 0) GTEST_SKIP() << "root ignores directory permissions";
  namespace fs       = std::filesystem;
  const fs::path dir = "drop_errors";
  fs::remove_all(dir);
  fs::create_directories(dir / "locked");
  fs::create_directories(dir / "blind");
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "STORAGE 'drop_errors'\n"
                          "DECLARE a INTEGER STREAM src, 1 TEXTFILE 'data.txt'\n"
                          "SELECT a+1 STREAM stuck FROM src FILE 'locked/stuck'\n"
                          "SELECT a+2 STREAM unlisted FROM src FILE 'blind/unlisted'\n"
                          "SELECT a+3 STREAM writable FROM src\n")
                .status,
            "OK");
  compiler cm(plan);
  ASSERT_EQ(cm.compile(), "OK");
  ASSERT_EQ(planStreamNames(plan).back(), "writable") << "kontrola: rodzina do usuniecia stoi za wezlami z bledami";
  for (const std::string file : {"locked/stuck", "blind/unlisted", "blind/unlisted_segment_0", "writable", "writable.desc"})
    std::ofstream(dir / file) << "stale";
  fs::permissions(dir / "locked", fs::perms::owner_read | fs::perms::owner_exec);
  fs::permissions(dir / "blind", fs::perms::owner_write | fs::perms::owner_exec);

  ASSERT_RDB_OK(dropStalePlanArtifacts(plan));

  fs::permissions(dir / "locked", fs::perms::owner_all);
  fs::permissions(dir / "blind", fs::perms::owner_all);
  EXPECT_TRUE(fs::exists(dir / "locked/stuck"));
  EXPECT_FALSE(fs::exists(dir / "blind/unlisted"));
  EXPECT_TRUE(fs::exists(dir / "blind/unlisted_segment_0"));
  EXPECT_FALSE(fs::exists(dir / "writable"));
  EXPECT_FALSE(fs::exists(dir / "writable.desc"));
  fs::remove_all(dir);
}

// Zakres i klasy odmowy checkKeptStores: deklaracje, strumienie MEMORY i nazwy spoza listy nie sa
// badane, wezel bez `.desc` jest pomijany, `.desc` niebedacy plikiem to K2, a blad lstat inny niz
// ENOENT - K4 z errno. Z kilku rozjazdow wraca pierwszy w kolejnosci planu.
TEST(PlanSource, kept_store_check_scope_and_error_classes) {
  // covers: plansource.check-kept-stores.2~1, plansource.check-kept-stores.3~1, plansource.check-kept-stores.4~1
  // covers: plansource.check-kept-stores.6~1, plansource.check-kept-stores.7~1
  namespace fs       = std::filesystem;
  const fs::path dir = "kept_scope";
  fs::remove_all(dir);
  fs::create_directory(dir);
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "ROTATION 'kept_scope_counter.txt'\n"
                          "STORAGE 'kept_scope'\n"
                          "DECLARE a INTEGER STREAM src, 1 TEXTFILE 'data.txt'\n"
                          "SELECT a+1 STREAM one FROM src RETENTION 5 2 STORAGE DIRECT\n"
                          "SELECT a+2 STREAM two FROM src RETENTION 5 2 STORAGE DIRECT\n"
                          "SELECT a+3 STREAM vol FROM src VOLATILE\n")
                .status,
            "OK");
  compiler cm(plan);
  ASSERT_EQ(cm.compile(), "OK");
  const auto names = planStreamNames(plan);
  ASSERT_LT(std::ranges::find(names, "one"), std::ranges::find(names, "two")) << "kontrola kolejnosci planu";

  const std::string foreign = "{ INTEGER x RETENTION 7 7 TYPE DIRECT }";
  std::ofstream(dir / "src.desc") << foreign;
  std::ofstream(dir / "vol.desc") << foreign;
  EXPECT_EQ(checkKeptStores(plan, {}).message, "") << "deklaracja, MEMORY i wezly bez .desc nie sa badane";
  EXPECT_EQ(checkKeptStores(plan, {}, {"vol", "src"}).message, "");

  std::ofstream(dir / "two.desc") << foreign;
  std::ofstream(dir / "one.desc") << foreign;
  const auto mismatch = checkKeptStores(plan, {});
  EXPECT_EQ(mismatch.cls, rdb::ErrorClass::Plan);
  EXPECT_TRUE(mismatch.message.starts_with("Stream 'one'")) << mismatch.message;
  EXPECT_TRUE(checkKeptStores(plan, {}, {"two"}).message.starts_with("Stream 'two'"));

  fs::remove(dir / "one.desc");
  fs::create_directory(dir / "one.desc");
  const auto notFile = checkKeptStores(plan, {});
  EXPECT_EQ(notFile.cls, rdb::ErrorClass::Plan);
  EXPECT_TRUE(notFile.message.contains("is not a regular file")) << notFile.message;

  fs::remove_all(dir);
  std::ofstream(dir) << "not a directory";
  const auto lstatError = checkKeptStores(plan, {});
  EXPECT_EQ(lstatError.cls, rdb::ErrorClass::Environment);
  EXPECT_EQ(lstatError.err, ENOTDIR);
  fs::remove(dir);
}

// Zakres i klasy odmowy checkDescriptorFiles, ktorych nie dotykaja testy wyzej: MEMORY pod rotacja
// przy pustej liscie, TYPE spoza typow deklaracji, klasa K2 rozjazdu TYPE, REF i REF wyniku oraz
// `.desc` niebedacy plikiem i blad lstat.
TEST(PlanSource, descriptor_file_check_scope_and_error_classes) {
  // covers: plansource.check-descriptor-files.1~2, plansource.check-descriptor-files.2~1, plansource.check-descriptor-files.3~1
  // covers: plansource.check-descriptor-files.6~1, plansource.check-descriptor-files.7~1, plansource.check-descriptor-files.8~1
  namespace fs       = std::filesystem;
  const fs::path dir = "desc_scope";
  fs::remove_all(dir);
  fs::create_directory(dir);
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "ROTATION 'desc_scope_counter.txt'\n"
                          "STORAGE 'desc_scope'\n"
                          "DECLARE a INTEGER STREAM src, 1 TEXTFILE 'data.txt'\n"
                          "SELECT a+1 STREAM one FROM src\n"
                          "SELECT a+2 STREAM two FROM src\n"
                          "SELECT a+3 STREAM vol FROM src VOLATILE\n")
                .status,
            "OK");
  compiler cm(plan);
  ASSERT_EQ(cm.compile(), "OK");
  const auto names = planStreamNames(plan);
  ASSERT_LT(std::ranges::find(names, "one"), std::ranges::find(names, "two")) << "kontrola kolejnosci planu";

  std::ofstream(dir / "vol.desc") << "{ DOUBLE v TYPE UNKNOWN }";
  EXPECT_EQ(checkDescriptorFiles(plan, {}).message, "") << "MEMORY pod rotacja znika przy starcie";
  EXPECT_EQ(checkDescriptorFiles(plan, {}, {"vol"}).message, "") << "i przy imporcie ad hoc";
  fs::remove(dir / "vol.desc");
  std::ofstream(dir / "one.desc") << "{ INTEGER one_0 TYPE UNKNOWN }";
  EXPECT_TRUE(checkDescriptorFiles(plan, {}, {"one"}).message.contains("unsupported storage type"));

  std::ofstream(dir / "two.desc") << "{ INTEGER two_0 REF \"elsewhere\" }";
  std::ofstream(dir / "one.desc") << "{ INTEGER one_0 REF \"elsewhere\" }";
  const auto moved = checkDescriptorFiles(plan, {});
  EXPECT_EQ(moved.cls, rdb::ErrorClass::Plan);
  EXPECT_TRUE(moved.message.starts_with("stream 'one'")) << moved.message;
  fs::remove(dir / "one.desc");
  fs::remove(dir / "two.desc");

  const auto declared = [&](const std::string &desc) {
    std::ofstream(dir / "src.desc") << desc;
    return checkDescriptorFiles(plan, {});
  };
  const auto wrongKind = declared("{ INTEGER a REF \"data.txt\" TYPE DIRECT }");
  EXPECT_EQ(wrongKind.cls, rdb::ErrorClass::Plan);
  EXPECT_TRUE(wrongKind.message.contains("unsupported storage type 'DIRECT'")) << wrongKind.message;
  const auto wrongType = declared("{ INTEGER a REF \"data.txt\" TYPE BINFILE }");
  EXPECT_EQ(wrongType.cls, rdb::ErrorClass::Plan);
  EXPECT_TRUE(wrongType.message.contains("was written for TYPE BINFILE")) << wrongType.message;
  const auto wrongRef = declared("{ INTEGER a REF \"other.txt\" TYPE TEXTSOURCE }");
  EXPECT_EQ(wrongRef.cls, rdb::ErrorClass::Plan);
  EXPECT_TRUE(wrongRef.message.contains("was written for source 'other.txt'")) << wrongRef.message;

  fs::remove(dir / "src.desc");
  fs::create_directory(dir / "src.desc");
  const auto notFile = checkDescriptorFiles(plan, {});
  EXPECT_EQ(notFile.cls, rdb::ErrorClass::Plan);
  EXPECT_TRUE(notFile.message.contains("is not a regular file")) << notFile.message;

  fs::remove_all(dir);
  std::ofstream(dir) << "not a directory";
  const auto lstatError = checkDescriptorFiles(plan, {});
  EXPECT_EQ(lstatError.cls, rdb::ErrorClass::Environment);
  EXPECT_EQ(lstatError.err, ENOTDIR);
  fs::remove(dir);
}

// Kontrola zrodel deklarowanych: wyniki nie sa zrodlami, ENOTDIR to K4 jak brak pliku,
// inny blad stat to K4 z errno, rozjazd rodzaju to K2, a forma przestarzala podpowiada slowo.
TEST(PlanSource, declared_source_check_scope_classes_and_deprecated_hints) {
  // covers: plansource.check-declared-sources.1~1, plansource.check-declared-sources.3~2, plansource.check-declared-sources.4~1
  // covers: plansource.check-declared-sources.5~1
  namespace fs       = std::filesystem;
  const fs::path dir = "declared_scope";
  fs::remove_all(dir);
  fs::create_directory(dir);
  const std::string fifo    = (dir / "feed.fifo").string();
  const std::string regular = (dir / "values.dat").string();
  const std::string loop    = (dir / "loop").string();
  // Prefiks wybiera przestarzale DEVICE, ale /dev/.. prowadzi do zwyklego pliku testu.
  const std::string device = "/dev/.." + fs::absolute(regular).string();
  ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
  std::ofstream(regular) << "1\n";
  ASSERT_TRUE(fs::is_regular_file(device));
  fs::create_symlink("loop", loop);

  const auto check = [](const std::string &text) {
    qTree plan;
    EXPECT_EQ(parsePlanText(plan, text).status, "OK") << text;
    return withinFiveSeconds([&plan] { return checkDeclaredSources(plan); });
  };
  const auto declare = [&check](const std::string &type, const std::string &source) {
    return check("DECLARE a " + type + " STREAM src, 1 " + source + "\n");
  };

  EXPECT_EQ(
      check("DECLARE a INTEGER STREAM src, 1 BINFILE '" + regular + "'\nSELECT a STREAM out FROM src FILE '" + fifo + "'\n")
          .message,
      "")
      << "plik wyniku nie jest zrodlem";
  const auto underFile = declare("INTEGER", "BINFILE '" + regular + "/x'");
  EXPECT_EQ(underFile.cls, rdb::ErrorClass::Environment);
  EXPECT_EQ(underFile.err, ENOTDIR);
  const auto looped = declare("INTEGER", "BINFILE '" + loop + "'");
  EXPECT_EQ(looped.cls, rdb::ErrorClass::Environment);
  EXPECT_EQ(looped.err, ELOOP);
  EXPECT_EQ(declare("INTEGER", "BINFILE '" + fifo + "'").cls, rdb::ErrorClass::Plan);
  EXPECT_EQ(declare("INTEGER", "FILE '" + device + "'").message,
            "stream 'src': DEVICE '" + device +
                "' is a regular file, not a character device or FIFO (deprecated FILE resolved this path as DEVICE; declare "
                "it with BINFILE or TEXTFILE)");
  EXPECT_EQ(declare("INTEGER", "FILE '" + dir.string() + "'").message,
            "stream 'src': BINFILE '" + dir.string() +
                "' is a directory, not a regular file (deprecated FILE resolved this path as BINFILE)");

  fs::remove_all(dir);
}

// Brzegi checkStorageDirectory: plan z samych dyrektyw i katalog roboczy nie maja czego sprawdzac,
// "/" zostaje "/", odmowa braku podaje sciezke bezwzgledna i polecenie, ENOTDIR ze stat to K2, a
// inny blad stat - K4.
TEST(PlanSource, storage_directory_check_edges) {
  // covers: plansource.check-storage-directory.1~1, plansource.check-storage-directory.2~1
  // covers: plansource.check-storage-directory.3~1, plansource.check-storage-directory.4~1
  namespace fs              = std::filesystem;
  const std::string missing = "storage_edges_missing";
  const std::string file    = "storage_edges_file";
  const std::string loop    = "storage_edges_loop";
  fs::remove_all(missing);
  fs::remove(file);
  fs::remove(loop);
  std::ofstream(file) << "not a directory";
  fs::create_symlink(loop, loop);

  qTree directives;
  ASSERT_EQ(parsePlanText(directives, "STORAGE '" + missing + "'\n").status, "OK");
  EXPECT_EQ(checkStorageDirectory(directives, {}).message, "");
  qTree bare;
  ASSERT_EQ(parsePlanText(bare, "DECLARE a INTEGER STREAM src, 1 TEXTFILE 'data.txt'\n").status, "OK");
  EXPECT_EQ(checkStorageDirectory(bare, {}).message, "");
  EXPECT_EQ(checkStorageDirectory(bare, "//").message, "");

  const auto absent = checkStorageDirectory(bare, missing);
  EXPECT_EQ(absent.cls, rdb::ErrorClass::Plan);
  EXPECT_EQ(absent.err, ENOENT);
  EXPECT_TRUE(absent.message.contains(absolutePathOf(missing))) << absent.message;
  EXPECT_TRUE(absent.message.contains("mkdir -p " + missing)) << absent.message;
  EXPECT_FALSE(fs::exists(missing));

  const auto underFile = checkStorageDirectory(bare, file + "/sub");
  EXPECT_EQ(underFile.cls, rdb::ErrorClass::Plan);
  EXPECT_EQ(underFile.err, ENOTDIR);
  const auto looped = checkStorageDirectory(bare, loop);
  EXPECT_EQ(looped.cls, rdb::ErrorClass::Environment);
  EXPECT_EQ(looped.err, ELOOP);

  fs::remove(file);
  fs::remove(loop);
}

// checkPlanStorage zwraca odmowe pierwszej kontroli w porzadku: zachowane magazyny, deskryptory,
// zrodla, pliki wyjscia. Kazdy krok usuwa jedna przyczyne. Licznika rotacji nie czyta.
TEST(PlanSource, plan_storage_check_order_and_counter_left_to_the_caller) {
  // covers: plansource.check-plan-storage.1~2, plansource.check-plan-storage.2~1
  namespace fs       = std::filesystem;
  const fs::path dir = "storage_order";
  fs::remove_all(dir);
  fs::create_directory(dir);
  const std::string source = (dir / "source").string();
  ASSERT_EQ(::mkfifo(source.c_str(), 0600), 0);
  std::ofstream(dir / "counter") << "invalid";
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "ROTATION 'storage_order/counter'\n"
                          "STORAGE 'storage_order'\n"
                          "DECLARE a INTEGER STREAM src, 1 BINFILE '" +
                              source +
                              "'\n"
                              "SELECT a+1 STREAM out FROM src FILE 'missing/out' STORAGE DIRECT\n")
                .status,
            "OK");
  compiler cm(plan);
  ASSERT_EQ(cm.compile(), "OK");
  ASSERT_FALSE(checkRotationCounter(plan).refusal.empty()) << "kontrola: licznik jest wadliwy";

  std::ofstream(dir / "out.desc") << "{ INTEGER out_0 RETENTION 5 3 REF \"x\" }";
  EXPECT_TRUE(withinFiveSeconds([&plan] { return checkPlanStorage(plan, {}); }).message.starts_with("Stream 'out' keeps"));
  std::ofstream(dir / "out.desc") << "{ INTEGER out_0 REF \"x\" }";
  EXPECT_TRUE(withinFiveSeconds([&plan] { return checkPlanStorage(plan, {}); }).message.contains("moves the stream's data"));
  fs::remove(dir / "out.desc");
  EXPECT_TRUE(withinFiveSeconds([&plan] { return checkPlanStorage(plan, {}); }).message.contains("is a FIFO"));
  fs::remove(source);
  std::ofstream(source) << "1\n";
  EXPECT_TRUE(checkPlanStorage(plan, {}).message.contains("cannot open output file"));
  fs::create_directory(dir / "missing");
  EXPECT_EQ(checkPlanStorage(plan, {}).message, "");

  fs::remove_all(dir);
}

/// `FILE` zakonczony ukosnikiem nie ma nazwy pliku. Strumien MEMORY przechodzi kontrole plikow wyjscia, wiec
/// taki plan dochodzi do sprzatania, a ono nie moze uznac calej zawartosci katalogu za segmenty strumienia.
TEST(PlanSource, cleanup_of_a_file_clause_without_a_name_keeps_the_directory_contents) {
  // covers: plansource.drop-stale-plan-artifacts.3~1
  namespace fs       = std::filesystem;
  const fs::path dir = "nameless_file";
  fs::remove_all(dir);
  fs::create_directories(dir / "sub");
  std::ofstream(dir / "sub/foreign.txt") << "7";
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "STORAGE 'nameless_file'\n"
                          "DECLARE a INTEGER STREAM src, 1 TEXTFILE 'data.txt'\n"
                          "SELECT a STREAM y FROM src FILE 'sub/' STORAGE memory\n")
                .status,
            "OK");
  ASSERT_RDB_OK(dropStalePlanArtifacts(plan));
  EXPECT_EQ(contentOf(dir / "sub/foreign.txt"), "7");
  fs::remove_all(dir);
}

/// Dwa wezly planu przy jednym pliku. Do 0.1.16 start przyjmowal taki plan: dwa wyniki w jednym magazynie
/// konczyly proces bledem krytycznym przy pierwszym zapisie, a wynik wskazujacy zrodlo - przez `FILE` albo
/// sama nazwe strumienia - kasowal plik uzytkownika w sprzataniu przed startem. Kolizja dotyczy calej
/// rodziny plikow, bo cala rodzine kasuje start.
TEST(PlanSource, plan_with_two_owners_of_one_file_is_refused_before_any_change) {
  // covers: plansource.check-file-owners.1~1, plansource.check-file-owners.2~1, plansource.check-file-owners.3~1
  // covers: plansource.check-file-owners.4~1, plansource.check-file-owners.5~1, plansource.check-file-owners.6~1
  // covers: plansource.check-file-owners.7~2, plansource.check-plan-storage.1~2
  namespace fs       = std::filesystem;
  const fs::path dir = "file_owners";
  const auto check   = [&dir](const std::string &queries, const std::vector<std::string> &names = {}) {
    fs::remove_all(dir);
    fs::create_directories(dir / "store/sub");
    const std::vector<std::string> kept{"data.txt",        "counter",         "store/live", "store/live.meta",
                                        "store/live.desc", "store/input.txt", "store/out"};
    for (const auto &name : kept)
      std::ofstream(dir / name) << "7";
    fs::create_symlink("store/out", dir / "link.txt");
    fs::create_symlink("../data.txt", dir / "store/alias");
    qTree plan;
    const std::string source = "DECLARE a INTEGER STREAM src, 1 TEXTFILE 'file_owners/data.txt'\n";
    EXPECT_EQ(parsePlanText(plan, "STORAGE 'file_owners/store'\n" + source + queries).status, "OK");
    EXPECT_EQ(compiler(plan).compile(), "OK");
    const auto refusal = checkPlanStorage(plan, {}, names);
    for (const auto &name : kept)
      EXPECT_EQ(contentOf(dir / name), "7") << name;
    return refusal;
  };
  const auto refused = [&check](const std::string &queries, const std::string &reason,
                                const std::vector<std::string> &names = {}) {
    SCOPED_TRACE(queries);
    const auto refusal = check(queries, names);
    EXPECT_EQ(refusal.cls, rdb::ErrorClass::Plan);
    EXPECT_TRUE(refusal.message.contains(reason)) << "odmowa: '" << refusal.message << "'";
  };
  const auto accepted = [&check](const std::string &queries, const std::vector<std::string> &names = {}) {
    SCOPED_TRACE(queries);
    EXPECT_EQ(check(queries, names).message, "");
  };
  const std::string live = "SELECT a STREAM live FROM src\n";

  // Wynik i wynik: ta sama nazwa, nazwa innego strumienia, inny zapis sciezki, reszta rodziny.
  refused("SELECT a STREAM x FROM src FILE 'same'\nSELECT a+1 STREAM y FROM src FILE 'same'\n", "is in use by stream");
  refused(live + "SELECT a+1 STREAM y FROM src FILE 'live'\n", "is in use by stream");
  refused(live + "SELECT a+1 STREAM y FROM src FILE 'sub/../live'\n", "is in use by stream");
  refused(live + "SELECT a+1 STREAM y FROM src FILE 'live.meta'\n", "is in use by stream");
  refused(live + "SELECT a+1 STREAM y FROM src FILE 'live.desc'\n", "is in use by stream");
  refused("SELECT a STREAM x FROM src RETENTION 10 2\nSELECT a+1 STREAM y FROM src FILE 'x_segment_0'\n", "is in use by stream");
  refused("SELECT a STREAM x_segment_0 FROM src\nSELECT a+1 STREAM x FROM src\n", "is in use by stream");
  refused("SELECT a STREAM y FROM src FILE 'y.desc'\n", "is in use by stream 'y'");
  // Na systemie plikow nieczulym na wielkosc liter (domyslnie macOS) to jeden plik - jak przy DO DUMP.
  refused(live + "SELECT a+1 STREAM Live FROM src\n", "is in use by stream");
  // MEMORY nie ma danych na dysku, ale .meta i klucz w Memory Store biora sie z tej samej nazwy.
  refused("SELECT a STREAM x FROM src FILE 'same' STORAGE memory\nSELECT a+1 STREAM y FROM src FILE 'same' STORAGE memory\n",
          "is in use by stream");
  refused("SELECT a STREAM x FROM src FILE 'same' STORAGE memory\nSELECT a+1 STREAM y FROM src FILE 'same'\n",
          "is in use by stream");

  // Wynik i zrodlo albo deskryptor deklaracji, takze bez klauzuli FILE i przez dowiazanie.
  refused("SELECT a STREAM y FROM src FILE '../data.txt'\n", "is in use by stream 'src'");
  refused("SELECT a STREAM y FROM src FILE 'src.desc'\n", "is in use by stream 'src'");
  refused("DECLARE b INTEGER STREAM in, 1 TEXTFILE 'file_owners/store/out'\nSELECT b STREAM out FROM in\n",
          "is in use by stream 'in'");
  refused("DECLARE b INTEGER STREAM in, 1 TEXTFILE 'file_owners/link.txt'\nSELECT b STREAM out FROM in\n",
          "is in use by stream 'in'");

  refused("DECLARE b INTEGER STREAM in, 1 TEXTFILE 'file_owners/store/out_segment_3'\nSELECT b STREAM out FROM in\n",
          "is in use by stream 'in'");

  refused("ROTATION 'file_owners/counter'\nSELECT a STREAM y FROM src FILE '../counter'\n", "is the rotation counter");

  // Lista nazw (ad hoc): liczy sie plik nowego wyniku. Nowa deklaracja moze czytac plik, ktory plan pisze.
  refused(live + "SELECT a+1 STREAM ah FROM src FILE 'live'\n", "is in use by stream 'live'", {"ah"});
  accepted(live + "DECLARE b INTEGER STREAM ah, 1 BINFILE 'file_owners/store/live'\n", {"ah"});

  // Bez kolizji: jedno zrodlo dwoch deklaracji, zrodlo w katalogu magazynu, nazwa deklaracji jako FILE.
  accepted(
      "DECLARE b INTEGER STREAM in, 1 TEXTFILE 'file_owners/data.txt'\nSELECT a STREAM x FROM src\nSELECT b STREAM y FROM in\n");
  accepted("DECLARE b INTEGER STREAM in, 1 TEXTFILE 'file_owners/store/input.txt'\nSELECT b STREAM y FROM in\n");
  accepted("SELECT a STREAM y FROM src FILE 'src'\n");
  accepted(live + "SELECT a+1 STREAM y FROM src FILE 'sub/live'\n");
  // Sprzatanie usunie samo dowiazanie, nie zrodlo, na ktore ono wskazuje.
  accepted("SELECT a STREAM y FROM src FILE 'alias' STORAGE memory\n");
  fs::remove_all(dir);
}

/// Koniec sesji `:ROTATION` przemianowuje pliki wynikow na `.old<N>`. Do 0.1.18 plan mogl czytac albo pisac plik o
/// takiej nazwie i tracil go bez bledu (#740). Archiwum zapisane wczesniej wolno czytac, ale nie wolno po nim pisac.
TEST(PlanSource, plan_using_the_name_of_a_rotation_archive_is_refused_before_any_change) {
  // covers: plansource.check-file-owners.7~2, plansource.check-file-owners.8~1, plansource.check-file-owners.9~1
  namespace fs       = std::filesystem;
  const fs::path dir = "archive_names";
  // Odmowa kontroli plikow; counter pusty = pliku licznika nie ma.
  const auto check = [&dir](const std::string &queries, const std::string &counter, const std::vector<std::string> &names = {},
                            const std::optional<int> session = {}, const std::string &rotation = "store/counter") {
    fs::remove_all(dir);
    fs::create_directories(dir / "store");
    std::ofstream(dir / "store/out.old5") << "7";
    fs::create_symlink("store/out.old5", dir / "link.txt");
    if (!counter.empty()) std::ofstream(dir / rotation) << counter;
    qTree plan;
    const std::string head = rotation.empty() ? "" : "ROTATION 'archive_names/" + rotation + "'\n";
    EXPECT_EQ(parsePlanText(plan, head +
                                      "STORAGE 'archive_names/store'\n"
                                      "DECLARE a INTEGER STREAM src, 1 TEXTFILE 'archive_names/data.txt'\n" +
                                      queries)
                  .status,
              "OK");
    EXPECT_EQ(compiler(plan).compile(), "OK");
    const auto refusal = checkFileOwners(plan, {}, names, session);
    if (counter.empty())
      EXPECT_FALSE(fs::exists(dir / "store/counter"));
    else
      EXPECT_EQ(contentOf(dir / rotation), counter);
    EXPECT_EQ(contentOf(dir / "store/out.old5"), "7");
    EXPECT_EQ(refusal.cls, rdb::ErrorClass::Plan);
    return refusal.message;
  };
  const std::string out = "SELECT a STREAM out FROM src\nSELECT a STREAM ring FROM src RETENTION 10 2\n";
  const auto reads      = [&out](const std::string &file) {
    return out + "DECLARE b INTEGER STREAM in, 1 TEXTFILE 'archive_names/" + file + "'\n";
  };
  const auto writes = [&out](const std::string &tail) { return out + "SELECT a STREAM y FROM src " + tail + "\n"; };
  const auto expect = [](const std::string &refusal, const std::string &reason) {
    if (reason.empty())
      EXPECT_EQ(refusal, "");
    else
      EXPECT_TRUE(refusal.contains(reason)) << "odmowa: '" << refusal << "'";
  };
  const std::string source = "source 'archive_names/", taken = "is named like a rotation archive of stream 'out'";

  // Zrodlo: bez licznika sesja ma numer 0, z licznikiem 5 archiwa 0..4 sa juz zapisane.
  expect(check(reads("store/out.old0"), ""), source + "store/out.old0' " + taken);
  expect(check(reads("store/out.old0"), "5"), "");
  expect(check(reads("store/out.old4"), "5"), "");
  expect(check(reads("store/out.old5"), "5"), "(the next one gets number 5)");
  // Numer spoza najblizszej sesji: plan dzialalby kilka sesji, a potem stracil zrodlo.
  expect(check(reads("store/out.old7"), "5"), taken);
  for (const std::string file : {"out.shadow.old5", "out.meta.old5", "out.meta.shadow.old5", "OUT.old5"})
    expect(check(reads("store/" + file), "5"), taken);
  for (const std::string file : {"ring.old5", "ring_segment_3.old5", "ring_segment_3.shadow.old5"})
    expect(check(reads("store/" + file), "5"), "is named like a rotation archive of stream 'ring'");
  expect(check(reads("link.txt"), "5"), taken);
  // Nazwy, ktorych rotacja nie nada: inny plik, inny katalog, zapis z zerami, deskryptor.
  for (const std::string file : {"store/other.old5", "out.old5", "store/out.old05", "store/out.desc.old5", "store/out.old"})
    expect(check(reads(file), "5"), "");
  // Bez rotacji i dla strumienia MEMORY archiwow nie ma.
  expect(check(reads("store/out.old5"), "", {}, {}, ""), "");
  expect(check("SELECT a STREAM out FROM src STORAGE memory\nDECLARE b INTEGER STREAM in, 1 TEXTFILE "
               "'archive_names/store/out.old5'\n",
               "5"),
         "");
  // Wadliwy licznik zglasza osobno checkRotationCounter(), a bez numeru zrodla nie da sie ocenic.
  expect(check(reads("store/out.old5"), "broken"), "");

  // Plik zapisywany: kazdy numer, bo start skasowalby albo przeniosl takze archiwum dawnej sesji.
  for (const std::string counter : {"", "5", "broken"}) {
    SCOPED_TRACE(counter);
    expect(check(writes("FILE 'out.old2'"), counter), "stream 'y': file 'archive_names/store/out.old2' " + taken);
    expect(check(writes("FILE 'out.old2' STORAGE memory"), counter), taken);
  }
  expect(check(writes("FILE 'out.old2'"), "", {}, {}, ""), "");
  expect(check(writes(""), "5", {}, {}, "store/out.old2"), "the rotation counter file");
  expect(check(writes(""), "5", {}, {}, "store/out.meta.old2"), taken);

  // Ad hoc: archiwa zapisze biezaca sesja 4, a w liczniku stoi juz 5. Liczy sie tylko para z nowym strumieniem.
  expect(check(reads("store/out.old4"), "5", {"in"}, 4), "(the next one gets number 4)");
  expect(check(reads("store/out.old4"), "5", {"out"}, 4), taken);
  expect(check(reads("store/out.old3"), "5", {"in"}, 4), "");
  expect(check(reads("store/out.old4"), "5", {"ring"}, 4), "");
  expect(check(writes("FILE 'out.old2'"), "5", {"y"}, 4), taken);
  expect(check(writes("FILE 'out.old2'"), "5", {"out"}, 4), taken);
  expect(check(writes("FILE 'out.old2'"), "5", {"ring"}, 4), "");
  expect(check(writes(""), "5", {"y"}, 4, "store/out.old2"), "");
  fs::remove_all(dir);
}

/// Numer z licznika nosza juz archiwa, gdy ktos skasowal albo cofnal licznik. Do 0.1.18 sesja je nadpisywala (#740).
/// Zajety jest numer archiwum dowolnego pliku dowolnego wezla planu, takze gdy pliku roboczego nie ma.
TEST(PlanSource, start_skips_numbers_of_existing_archives) {
  // covers: plansource.drop-stale-plan-artifacts.8~1
  const FamilyStore store(true);
  const auto archive = [&store](const std::string &name) { std::ofstream(store.dir / name) << "kept"; };
  const auto next    = [&store](const std::string &counter) {
    std::filesystem::remove(store.counter);
    if (!counter.empty()) std::ofstream(store.counter) << counter;
    EXPECT_RDB_OK(dropStalePlanArtifacts(store.plan));
    return contentOf(store.counter);
  };
  EXPECT_EQ(next(""), "") << "bez archiwow start nie tworzy licznika";

  for (const char *name : {"seg.old0", "named.dat.meta.old1", "seg_segment_4.shadow.old2", "seg.old4", "seg.desc.old3",
                           "stranger.old3", "src.old3", "seg.old03"})
    archive(name);
  EXPECT_EQ(next(""), "3") << "numer 3 nosza tylko pliki spoza archiwow planu";
  EXPECT_EQ(next("1"), "3");
  EXPECT_EQ(next("3"), "3");
  EXPECT_EQ(next("4"), "5");
  EXPECT_EQ(contentOf(store.dir / "seg.old0"), "kept");

  // Zastane pliki przerwanej sesji biora swoj numer 3, a nowa sesja mija zajety numer 4.
  store.leave("session 3");
  EXPECT_EQ(next("4"), "5");
  store.expectArchived(3, "session 3");
  EXPECT_EQ(contentOf(store.dir / "seg.old4"), "kept");
}

// Ostrzezenia o TIMEOUT ida w kolejnosci wierszy planu, choc kompilator stawia szybszy strumien
// wczesniej.
TEST(PlanSource, device_timeout_warnings_follow_the_plan_lines) {
  // covers: plansource.device-timeout-warnings.2~1
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "DECLARE a BYTE STREAM slow, 1 DEVICE '/dev/zero' TIMEOUT 2\n"
                          "DECLARE b BYTE STREAM fast, 1/10 DEVICE '/dev/zero' TIMEOUT 0.5\n"
                          "SELECT slow[0] STREAM out FROM slow\n")
                .status,
            "OK");
  compiler cm(plan);
  ASSERT_EQ(cm.compile(), "OK");
  const auto names = planStreamNames(plan);
  ASSERT_LT(std::ranges::find(names, "fast"), std::ranges::find(names, "slow")) << "kontrola: plan stoi w innej kolejnosci";

  EXPECT_EQ(deviceTimeoutWarnings(plan, std::nullopt),
            (std::vector<std::string>{
                "line 1: DECLARE slow: TIMEOUT 2 s (RQL) is longer than the interval 1 s; waiting overruns the slot",
                "line 2: DECLARE fast: TIMEOUT 0.5 s (RQL) is longer than the interval 0.1 s; waiting overruns the slot"}));
}

// Sciezki z dyrektyw: licznik z :ROTATION bezwzgledny, katalog z ostatniej :STORAGE, magazyny bez
// przestawienia przez REF zachowanego `.desc`. absolutePathOf: pusty napis, normalizacja, a przy
// bledzie weakly_canonical sciezka bezwzgledna, przy bledzie absolute - wejscie bez zmian.
TEST(PlanSource, path_helpers_follow_directives_and_normalize) {
  // covers: plansource.plan-stream-names.1~1, plansource.plan-counter-path.1~1, plansource.plan-storage-dir.1~1
  // covers: plansource.plan-store-paths.4~1, plansource.absolute-path-of.1~1, plansource.absolute-path-of.2~1
  namespace fs       = std::filesystem;
  const fs::path cwd = fs::current_path();
  const fs::path dir = "helpers_store";
  fs::remove_all(dir);
  fs::create_directory(dir);
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "ROTATION 'helpers_counter.txt'\n"
                          "STORAGE 'helpers_ignored'\n"
                          "STORAGE 'helpers_store'\n"
                          "DECLARE a INTEGER STREAM src, 1 TEXTFILE 'data.txt'\n"
                          "SELECT a+1 STREAM out FROM src\n")
                .status,
            "OK");
  EXPECT_EQ(planStreamNames(plan), (std::vector<std::string>{"src", "out"}));
  EXPECT_EQ(planCounterPath(plan), (cwd / "helpers_counter.txt").string());
  EXPECT_EQ(planStorageDir(plan, "/opt/rdb"), "helpers_store/") << "parser zapisuje katalog z separatorem";
  std::ofstream(dir / "out.desc") << "{ INTEGER out_0 REF \"elsewhere\" }";
  EXPECT_EQ(planStorePaths(plan, {}), (std::vector<std::string>{(cwd / "helpers_store/out").string()}));

  EXPECT_EQ(absolutePathOf(""), "");
  EXPECT_EQ(absolutePathOf("helpers_store/../helpers_x"), (cwd / "helpers_x").string());
  fs::create_symlink("helpers_loop", "helpers_loop");
  EXPECT_EQ(absolutePathOf("helpers_loop/../x"), (cwd / "helpers_loop/../x").string()) << "bez normalizacji";
  fs::remove("helpers_loop");

  fs::create_directory("helpers_gone");
  ASSERT_EQ(::chdir("helpers_gone"), 0);
  fs::remove(cwd / "helpers_gone");
  const std::string orphan = absolutePathOf("x");
  ASSERT_EQ(::chdir(cwd.c_str()), 0);
  EXPECT_EQ(orphan, "x");

  fs::remove_all(dir);
}

// Zakres checkOutputFilesOpenable i sprawdzane pliki: deklaracje i MEMORY pominiete nawet z listy,
// DEFAULT z RETENTION sprawdza `_segment_0` i jego cien, DIRECT bez cienia. Istniejace FIFO jest
// otwierane i odrzucane jako K2, ENOTDIR z open to K2, katalog bez prawa zapisu - K4.
TEST(PlanSource, output_preflight_scope_segments_shadows_and_permissions) {
  // covers: plansource.check-output-files-openable.1~1, plansource.check-output-files-openable.2~1
  // covers: plansource.check-output-files-openable.3~1, plansource.check-output-files-openable.4~1
  // covers: plansource.check-output-files-openable.5~1, plansource.check-output-files-openable.6~1
  namespace fs       = std::filesystem;
  const fs::path dir = "output_scope";
  fs::remove_all(dir);
  fs::create_directory(dir);
  qTree plan;
  ASSERT_EQ(parsePlanText(plan,
                          "STORAGE 'output_scope'\n"
                          "DECLARE a DOUBLE STREAM src, 1 TEXTFILE 'data.txt'\n"
                          "SELECT a STREAM seg FROM src RETENTION 5 2\n"
                          "SELECT a STREAM raw FROM src STORAGE DIRECT\n"
                          "SELECT a STREAM vol FROM src VOLATILE\n"
                          "SELECT a STREAM nested FROM src FILE 'plain/out' STORAGE DIRECT\n"
                          "SELECT a STREAM guarded FROM src FILE 'readonly/out' STORAGE DIRECT\n")
                .status,
            "OK");
  compiler cm(plan);
  ASSERT_EQ(cm.compile(), "OK");
  const auto check = [&plan](const std::string &name) { return checkOutputFilesOpenable(plan, {}, {name}); };

  fs::create_directory(dir / "src");
  fs::create_directory(dir / "vol");
  EXPECT_EQ(check("src").message, "");
  EXPECT_EQ(check("vol").message, "");

  EXPECT_EQ(check("seg").message, "");
  fs::create_directory(dir / "seg_segment_0");
  const auto segment = check("seg");
  EXPECT_EQ(segment.err, EISDIR);
  EXPECT_TRUE(segment.message.contains("seg_segment_0'")) << segment.message;
  fs::remove(dir / "seg_segment_0");
  fs::create_directory(dir / "seg_segment_0.shadow");
  EXPECT_TRUE(check("seg").message.contains("seg_segment_0.shadow")) << "DEFAULT sprawdza cien";
  fs::create_directory(dir / "seg_segment_0");
  EXPECT_TRUE(check("seg").message.contains("seg_segment_0'")) << "pierwsza odmowa: segment przed cieniem";
  fs::create_directory(dir / "raw.shadow");
  EXPECT_EQ(check("raw").message, "") << "DIRECT nie ma cienia";

  ASSERT_EQ(::mkfifo((dir / "raw").c_str(), 0600), 0);
  const auto fifo = withinFiveSeconds([&check] { return check("raw"); });
  EXPECT_EQ(fifo.cls, rdb::ErrorClass::Plan);
  EXPECT_TRUE(fifo.message.contains("is not a regular file")) << fifo.message;

  std::ofstream(dir / "plain") << "not a directory";
  const auto underFile = check("nested");
  EXPECT_EQ(underFile.cls, rdb::ErrorClass::Plan);
  EXPECT_EQ(underFile.err, ENOTDIR);

  if (::geteuid() != 0) {
    fs::create_directory(dir / "readonly");
    fs::permissions(dir / "readonly", fs::perms::owner_read | fs::perms::owner_exec);
    const auto readOnly = check("guarded");
    fs::permissions(dir / "readonly", fs::perms::owner_all);
    EXPECT_EQ(readOnly.cls, rdb::ErrorClass::Environment);
    EXPECT_EQ(readOnly.err, EACCES);
    EXPECT_FALSE(fs::exists(dir / "readonly/out"));
  }
  fs::remove_all(dir);
}

// Niedostepne wejscie nie oznacza EOF ani poprawnego strumienia NULL (#488).
TEST(PlanSource, missing_declared_sources_preserve_environment_class_errno_and_context) {
  // covers: plansource.check-declared-sources.3~2
  namespace fs       = std::filesystem;
  const fs::path dir = "declared_missing";
  fs::remove_all(dir);
  fs::create_directory(dir);
  std::ofstream(dir / "file") << "1\n";
  fs::create_symlink("absent", dir / "dangling");
  for (const std::string keyword : {"TEXTFILE", "BINFILE", "DEVICE"}) {
    for (const auto &[path, expected] : std::vector<std::pair<fs::path, int>>{{dir / "absent", ENOENT},
                                                                              {dir / "parent/input", ENOENT},
                                                                              {dir / "file/input", ENOTDIR},
                                                                              {dir / "dangling", ENOENT}}) {
      qTree plan;
      ASSERT_EQ(parsePlanText(plan, "DECLARE a INTEGER STREAM src, 1 " + keyword + " '" + path.string() + "'\n").status, "OK");
      const auto refusal = checkDeclaredSources(plan);
      EXPECT_EQ(refusal.cls, rdb::ErrorClass::Environment) << keyword << ": " << path;
      EXPECT_EQ(refusal.err, expected);
      EXPECT_TRUE(refusal.message.contains("stream 'src'")) << refusal.message;
      EXPECT_TRUE(refusal.message.contains(path.string())) << refusal.message;
      EXPECT_TRUE(refusal.message.contains(std::strerror(expected))) << refusal.message;
      EXPECT_TRUE(checkDeclaredSources(plan, {"other"}).message.empty());
    }
  }
  fs::remove_all(dir);
}
