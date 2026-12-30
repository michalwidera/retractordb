#include <gtest/gtest.h>

#include <sys/resource.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <variant>
#include <vector>

#include "fatalError.hpp"
#include "rdb/descriptor.hpp"
#include "rdb/embed/engine.hpp"
#include "rdb/embed/storageGuard.hpp"
#include "rdb/memoryStore.hpp"
#include "rdbResult.hpp"

// ctest -R '^ut_embedEngine' -V

// Magazyny zachowuja wskaznik na MemoryStore, wiec adres Engine musi pozostac staly.
// covers: engine.engine.2~1
static_assert(!std::is_copy_constructible_v<rdb::embed::Engine>);
static_assert(!std::is_copy_assignable_v<rdb::embed::Engine>);
static_assert(!std::is_move_constructible_v<rdb::embed::Engine>);
static_assert(!std::is_move_assignable_v<rdb::embed::Engine>);
// covers: engine.engine.3~1
static_assert(!std::is_default_constructible_v<rdb::embed::Engine>);
// covers: storageguard.storage-guard.12~1
static_assert(!std::is_copy_constructible_v<rdb::embed::StorageGuard>);
static_assert(!std::is_copy_assignable_v<rdb::embed::StorageGuard>);

//
// Fasada osadzenia (#446, C2): jeden obiekt = jedna instancja silnika w procesie.
//
// Demon buduje swoj stan raz, notatnik przy kazdej komorce. Do fazy 2 nie dalo sie tego SPRAWDZIC -
// stan byl globalny i nie istnial obiekt, ktory moglby go posiadac. Ten plik jest pierwszym
// miejscem, w ktorym ta teza staje sie asercja.
//
// C3 (#491) dolozyl plan: compile() + step() nad tym samym cialem slotu, ktore wykonuje usluga.
// Testy grupy embedEnginePlan czytaja zrodla z katalogu roboczego, a wyniki trzymaja
// w osobnych katalogach silnikow (#450).
//

namespace {

/// Pole TYPE nie jest danymi: attachStorage() czyta z niego nazwe typu magazynu, wiec "MEMORY"
/// wybiera backend pamieciowy (accessorFactory.cc).
rdb::Descriptor memoryBackedInteger() { return rdb::Descriptor{{"a", 4, 1, rdb::INTEGER}, {"MEMORY", 0, 0, rdb::TYPE}}; }

void writeOneRecord(rdb::storage &stream, const rdb::Descriptor &descriptor, int value) {
  auto *payload = stream.getPayload();
  payload->setNullBitset(std::vector<bool>(descriptor.size(), false));
  payload->setItem(0, value);
  ASSERT_EQ(rdbtest::ok(stream.write()), rdb::WriteStatus::Ok);
}

/// Zrodlo tekstowe: jedna liczba na wiersz, jak data.txt w it_untileof_stop.
void writeSource(const std::string &name, const std::vector<int> &values) {
  std::ofstream out(name);
  for (const int value : values)
    out << value << '\n';
}

/// Plan z it_untileof_stop: jedno zrodlo co 1/2 s, jeden SELECT podwajajacy wartosc.
std::string doublingPlan(const std::string &source) {
  return "DECLARE a INTEGER STREAM src, 1/2 TEXTFILE '" + source + "'\nSELECT a*2 STREAM dst FROM src\n";
}

int firstValue(const rdb::payload &record) { return std::get<int>(record.getItemVT(0).value()); }

/// Kategoria i przyczyna odmowy compile() albo nullopt, gdy plan przeszedl.
std::optional<rdb::Error> refusalOf(rdb::embed::Engine &engine, const std::string &rql) {
  const auto compiled = engine.compile(rql);
  if (!compiled) return compiled.error();
  return std::nullopt;
}

}  // namespace

// Sedno: DWA silniki, TA SAMA nazwa strumienia MEMORY, zero wspolnego stanu. Przed faza 2 pamiec
// magazynu MEMORY byla mapa `static` w faccmemory.cc, wiec ten przypadek nie mial jak przejsc.
TEST(embedEngine, two_engines_do_not_share_a_memory_stream) {
  // covers: engine.engine.1~1
  auto descriptor = memoryBackedInteger();

  auto firstOwner            = rdbtest::ok(rdb::embed::Engine::create());
  rdb::embed::Engine &first  = *firstOwner;
  auto secondOwner           = rdbtest::ok(rdb::embed::Engine::create());
  rdb::embed::Engine &second = *secondOwner;

  auto firstStream  = rdbtest::ok(first.openStorage("engine_iso", "engine_iso", "", "DEFAULT", false, false, -1));
  auto secondStream = rdbtest::ok(second.openStorage("engine_iso", "engine_iso", "", "DEFAULT", false, false, -1));
  ASSERT_RDB_OK(firstStream->attachDescriptor(&descriptor));
  ASSERT_RDB_OK(secondStream->attachDescriptor(&descriptor));
  firstStream->setDisposable(true);

  writeOneRecord(*firstStream, descriptor, 11);

  // Nowy magazyn czyta liczbe rekordow z akcesora przy dolaczeniu deskryptora, wiec widzi dokladnie
  // kubelek Memory Store swojego silnika.
  auto firstProbe  = rdbtest::ok(first.openStorage("engine_iso", "engine_iso", "", "DEFAULT", false, false, -1));
  auto secondProbe = rdbtest::ok(second.openStorage("engine_iso", "engine_iso", "", "DEFAULT", false, false, -1));
  ASSERT_RDB_OK(firstProbe->attachDescriptor(&descriptor));
  ASSERT_RDB_OK(secondProbe->attachDescriptor(&descriptor));

  EXPECT_EQ(firstProbe->getRecordsCount(), 1U) << "zapis nie trafil do Memory Store wlasnego silnika";
  EXPECT_EQ(secondProbe->getRecordsCount(), 0U) << "drugi silnik zobaczyl zapis pierwszego";
}

// Engine jest OPCJONALNY: magazyn zbudowany bez niego nadal uzywa instancji domyslnej procesu.
// Dlatego ta zmiana nic nie zmienia serwerowi ani xtrdb - zaden z nich o Engine nie wie.
//
// Domyslny Memory Store jest stanem CALEGO PROCESU; przypadek opiera sie na tym, ze plik testowy
// ma wlasna binarke, a kubelki znikaja z ostatnia instancja magazynu.
TEST(embedEngine, storage_built_without_an_engine_uses_the_process_default) {
  auto descriptor = memoryBackedInteger();

  ASSERT_TRUE(rdb::MemoryStore::processDefault().empty()) << "domyslny Memory Store nie byl pusty na starcie";

  auto engineOwner           = rdbtest::ok(rdb::embed::Engine::create());
  rdb::embed::Engine &engine = *engineOwner;
  auto looseOwner     = rdbtest::ok(rdb::storage::create("engine_default", "engine_default", "", "DEFAULT", false, false, -1));
  rdb::storage &loose = *looseOwner;
  ASSERT_RDB_OK(loose.attachDescriptor(&descriptor));
  loose.setDisposable(true);

  writeOneRecord(loose, descriptor, 37);

  EXPECT_FALSE(rdb::MemoryStore::processDefault().empty()) << "zapis bez silnika nie trafil do domyslnego Memory Store";
  EXPECT_TRUE(engine.memory().empty()) << "zapis bez silnika trafil do Memory Store silnika";
}

// Pusty qryID jest odrzucany na granicy API: Errc::Config z przyczyna, zanim powstanie magazyn.
// Odmowa nie podnosi zatrzasku uslugi ani nie konczy procesu hosta.
TEST(embedEngine, open_storage_failure_is_engine_fatal_not_process_exit) {
  // covers: engine.engine.22~1
  auto engineOwner           = rdbtest::ok(rdb::embed::Engine::create());
  rdb::embed::Engine &engine = *engineOwner;
  const auto opened          = engine.openStorage("", "engine_fatal", "", "DEFAULT", false, false, -1);
  ASSERT_RDB_ERROR(opened, rdb::Errc::Config, "qryID");
  EXPECT_FALSE(fatalErrorRaised.load()) << "odmowa API podniosla zatrzask uslugi";
}

// Ten sam plan i to samo wejscie, co it_untileof_stop, przez step() zamiast przez petle uslugi.
// Osiem rekordow wejscia daje osiem rekordow wyjscia, zadnego policzonego z all-null wstawionego za
// koniec pliku - dokladnie artefakt `xretractor -u`.
TEST(embedEnginePlan, compile_step_and_read_the_result) {
  // covers: engine.engine.7~1, engine.engine.18~1, engine.engine.19~1, engine.engine.20~2, engine.engine.24~1
  // covers: engine.engine.29~1
  const std::vector<int> input{10, 20, 30, 40, 50, 60, 70, 80};
  writeSource("plan_data.txt", input);

  auto engineOwner           = rdbtest::ok(rdb::embed::Engine::create());
  rdb::embed::Engine &engine = *engineOwner;
  ASSERT_FALSE(engine.hasPlan());
  ASSERT_RDB_OK(engine.compile(doublingPlan("plan_data.txt")));
  ASSERT_TRUE(engine.hasPlan());
  EXPECT_EQ(rdbtest::ok(engine.streams()), (std::vector<std::string>{"src", "dst"}));
  EXPECT_TRUE(rdbtest::ok(engine.isDeclared("src")));
  EXPECT_FALSE(rdbtest::ok(engine.isDeclared("dst")));

  std::uint64_t slots = 0;
  while (const auto slot = rdbtest::ok(engine.step())) {
    EXPECT_EQ(*slot, slots);
    ++slots;
  }
  EXPECT_TRUE(engine.endOfInput());
  EXPECT_FALSE(engine.failed());
  EXPECT_EQ(engine.slotsDone(), slots);
  EXPECT_EQ(engine.time(), boost::rational<std::int64_t>(static_cast<std::int64_t>(slots), 2));
  // Po koncu wejscia step() odpowiada nullopt i niczego nie liczy.
  EXPECT_FALSE(rdbtest::ok(engine.step()).has_value());
  EXPECT_EQ(engine.slotsDone(), slots);

  ASSERT_EQ(rdbtest::ok(engine.recordCount("dst")), input.size());
  for (std::size_t i = 0; i < input.size(); ++i)
    EXPECT_EQ(firstValue(rdbtest::ok(engine.record("dst", i))), input[i] * 2);
  EXPECT_EQ((*rdbtest::ok(engine.schema("dst")))[0].rname, "dst_0");

  // Projekcja gesta: te same wartosci jako double, wierszami.
  const auto block = rdbtest::ok(engine.project("dst", {0}, 2, 3));
  ASSERT_EQ(block.size(), 3U);
  EXPECT_DOUBLE_EQ(block[0], 60.0);
  EXPECT_DOUBLE_EQ(block[2], 100.0);

  EXPECT_RDB_ERROR(engine.record("dst", input.size()), rdb::Errc::Config);
  EXPECT_RDB_ERROR(engine.record("nosuch", 0), rdb::Errc::Config);
  EXPECT_RDB_ERROR(engine.project("dst", {7}, 0, 1), rdb::Errc::Config);

  engine.close();
  EXPECT_FALSE(engine.hasPlan());
  EXPECT_RDB_ERROR(engine.step(), rdb::Errc::Config);
  engine.close();  // idempotentne
}

// Izolacja Memory Store dla DZIALAJACEGO planu: dwa silniki licza strumien VOLATILE o tej samej nazwie
// z roznych wejsc. Zanim dataModel dostal Memory Store, oba pisalyby do jednej mapy procesu i drugi
// silnik czytalby wartosci pierwszego.
TEST(embedEnginePlan, two_engines_with_the_same_volatile_stream_stay_isolated) {
  // covers: engine.engine.1~1, engine.engine.26~2
  writeSource("low.txt", {1, 2, 3, 4});
  writeSource("high.txt", {100, 200, 300, 400});
  const auto plan = [](const std::string &source) {
    return "DECLARE a INTEGER STREAM src, 1 TEXTFILE '" + source + "'\nSELECT a*2 STREAM shared FROM src VOLATILE\n";
  };

  auto firstOwner            = rdbtest::ok(rdb::embed::Engine::create());
  rdb::embed::Engine &first  = *firstOwner;
  auto secondOwner           = rdbtest::ok(rdb::embed::Engine::create());
  rdb::embed::Engine &second = *secondOwner;
  ASSERT_RDB_OK(first.compile(plan("low.txt")));
  ASSERT_RDB_OK(second.compile(plan("high.txt")));
  while (rdbtest::ok(first.step())) {}
  while (rdbtest::ok(second.step())) {}

  ASSERT_EQ(rdbtest::ok(first.recordCount("shared")), 4U);
  ASSERT_EQ(rdbtest::ok(second.recordCount("shared")), 4U);
  EXPECT_EQ(firstValue(rdbtest::ok(first.record("shared", 3))), 8);
  EXPECT_EQ(firstValue(rdbtest::ok(second.record("shared", 3))), 800);
  EXPECT_FALSE(first.memory().empty()) << "strumien VOLATILE nie trafil do Memory Store pierwszego silnika";
  EXPECT_FALSE(second.memory().empty()) << "strumien VOLATILE nie trafil do Memory Store drugiego silnika";

  // Strumien VOLATILE jest pierscieniem o rozmiarze z kompilatora (tu: 1). Starszy rekord NIE
  // istnieje i nie wolno go udawac cudzym slotem - retainedFrom() to mowi, record() odmawia.
  EXPECT_EQ(rdbtest::ok(first.retainedFrom("shared")), 3U);
  EXPECT_RDB_ERROR(first.record("shared", 0), rdb::Errc::Config);
}

// Powtorne compile() w tym samym katalogu: artefakty poprzedniego planu schodza, TAKZE .desc
// deklaracji (#450). Bez tego zastany `src.desc` z REF na poprzedni plik odrzucilaby kontrola
// magazynu (#265) - a notatnik uruchamia komorki w jednym katalogu wielokrotnie.
TEST(embedEnginePlan, recompile_in_the_same_directory_reads_the_new_source) {
  // covers: engine.engine.5~1, engine.engine.16~1
  writeSource("first_source.txt", {1, 2, 3});
  writeSource("second_source.txt", {10, 20, 30});

  auto engineOwner           = rdbtest::ok(rdb::embed::Engine::create());
  rdb::embed::Engine &engine = *engineOwner;
  ASSERT_RDB_OK(engine.compile(doublingPlan("first_source.txt")));
  while (rdbtest::ok(engine.step())) {}
  EXPECT_EQ(firstValue(rdbtest::ok(engine.record("dst", 2))), 6);

  ASSERT_RDB_OK(engine.compile(doublingPlan("second_source.txt")));
  EXPECT_EQ(engine.slotsDone(), 0U);
  while (rdbtest::ok(engine.step())) {}
  ASSERT_EQ(rdbtest::ok(engine.recordCount("dst")), 3U) << "magazyn SELECT-a liczyl dalej od starych rekordow";
  EXPECT_EQ(firstValue(rdbtest::ok(engine.record("dst", 2))), 60) << "deklaracja czytala poprzedni plik zrodlowy";
}

// Odmowy planu i API maja kategorie wedlug miejsca wykrycia: parser, kompilator,
// ograniczenia osadzenia i magazyn. Brak planu jest odmowa wywolania API.
TEST(embedEnginePlan, refusals_carry_their_stage) {
  // covers: engine.engine.7~1, engine.engine.8~1, engine.engine.9~2
  writeSource("plan_data.txt", {1, 2});
  auto engineOwner           = rdbtest::ok(rdb::embed::Engine::create());
  rdb::embed::Engine &engine = *engineOwner;

  const auto expectCategory = [&engine](const std::string &rql, const rdb::Errc code) {
    const auto refused = refusalOf(engine, rql);
    ASSERT_TRUE(refused.has_value()) << "plan przeszedl: " << rql;
    EXPECT_EQ(refused->code(), code) << refused->message();
    EXPECT_FALSE(engine.hasPlan()) << "odrzucony plan nie ma prawa zostac planem silnika";
  };

  expectCategory("SELEKT nonsense FROM nowhere\n", rdb::Errc::Syntax);
  expectCategory("DECLARE a INTEGER STREAM src, 1 TEXTFILE 'plan_data.txt'\nSELECT a*2 STREAM dst FROM nosuch\n",
                 rdb::Errc::Compile);
  expectCategory("# nothing but a comment\n", rdb::Errc::Compile);
  expectCategory("STORAGE '.'\n", rdb::Errc::Compile);
  expectCategory(doublingPlan("plan_data.txt") + "RULE r ON dst WHEN dst[0] > 100 DO DUMP -1 TO 1\n", rdb::Errc::Compile);
  expectCategory(doublingPlan("plan_data.txt") + "RULE r ON dst WHEN dst[0] > 100 DO SYSTEM 'echo no'\n", rdb::Errc::Compile);
  expectCategory(doublingPlan("plan_data.txt") + "ROTATION 'counter.txt'\n", rdb::Errc::Compile);
  expectCategory("DECLARE a INTEGER STREAM src, 1 DEVICE '/dev/null'\nSELECT a*2 STREAM dst FROM src\n", rdb::Errc::Compile);
  // Zrodlo zlego rodzaju i brak katalogu :STORAGE to bledy planu. Brak pliku zrodla
  // pozostaje Errc::IO/ENOENT, sprawdzany osobno ponizej.
  expectCategory(doublingPlan("/dev/null"), rdb::Errc::Compile);
  expectCategory("STORAGE 'engine_missing_dir'\n" + doublingPlan("plan_data.txt"), rdb::Errc::Compile);
  expectCategory(doublingPlan("plan_data.txt") + "SELECT a+1 STREAM second FROM src FILE 'dst'\n", rdb::Errc::Compile);

  EXPECT_RDB_ERROR(engine.step(), rdb::Errc::Config, "no plan");
  EXPECT_RDB_ERROR(engine.streams(), rdb::Errc::Config, "no plan");
}

// Katalog magazynu silnika obowiazuje tylko plan bez :STORAGE, jak `[storage] dir` uslugi.
TEST(embedEnginePlan, storage_dir_is_a_default_and_the_directive_wins) {
  // covers: engine.engine.10~1
  writeSource("plan_data.txt", {5, 6, 7});
  auto defaultEngineOwner            = rdbtest::ok(rdb::embed::Engine::create());
  rdb::embed::Engine &defaultOwner   = *defaultEngineOwner;
  auto directiveEngineOwner          = rdbtest::ok(rdb::embed::Engine::create());
  rdb::embed::Engine &directiveOwner = *directiveEngineOwner;
  const std::string defaultDir       = defaultOwner.storageDir();
  const std::string directiveDir     = directiveOwner.storageDir();
  const std::string source           = std::filesystem::absolute("plan_data.txt").string();

  {
    auto engineOwner           = rdbtest::ok(rdb::embed::Engine::create(defaultDir));
    rdb::embed::Engine &engine = *engineOwner;
    ASSERT_RDB_OK(engine.compile(doublingPlan(source)));
    EXPECT_EQ(engine.storageDir(), std::filesystem::canonical(defaultDir).string());
    while (rdbtest::ok(engine.step())) {}
    EXPECT_EQ(rdbtest::ok(engine.recordCount("dst")), 3U);
  }
  EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(defaultDir) / "dst.desc"));

  {
    auto engineOwner           = rdbtest::ok(rdb::embed::Engine::create(defaultDir));
    rdb::embed::Engine &engine = *engineOwner;
    ASSERT_RDB_OK(engine.compile("STORAGE '" + directiveDir + "'\n" + doublingPlan(source)));
    EXPECT_EQ(engine.storageDir(), std::filesystem::canonical(directiveDir).string());
    while (rdbtest::ok(engine.step())) {}
    engine.close();
    EXPECT_EQ(engine.storageDir(), defaultDir);
  }
  EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(directiveDir) / "dst.desc"));
}

// Blokada dotyczy obiektu katalogu, takze dla dyrektywy STORAGE i aliasu sciezki.
// Odmowa drugiego silnika nie zmienia pierwszego planu; close() oddaje katalog.
TEST(embedEnginePlan, directory_lock_covers_storage_directives_and_aliases) {
  // covers: engine.engine.11~2, engine.engine.12~1, engine.engine.30~1, storageguard.storage-guard.3~1
  writeSource("ownership_source.txt", {3, 4});
  auto firstOwner             = rdbtest::ok(rdb::embed::Engine::create());
  rdb::embed::Engine &first   = *firstOwner;
  const std::string directory = first.storageDir();
  const std::string alias     = directory + "/../" + std::filesystem::path(directory).filename().string();
  auto secondOwner            = rdbtest::ok(rdb::embed::Engine::create());
  rdb::embed::Engine &second  = *secondOwner;
  const auto plan             = doublingPlan("ownership_source.txt");
  const auto alternate        = "STORAGE '" + alias + "'\n" + plan;
  ASSERT_RDB_OK(first.compile(plan));
  const auto failure = refusalOf(second, alternate);
  ASSERT_TRUE(failure.has_value());
  EXPECT_EQ(failure->code(), rdb::Errc::Config);
  EXPECT_EQ(failure->err(), EBUSY);
  EXPECT_FALSE(second.hasPlan());
  while (rdbtest::ok(first.step())) {}
  EXPECT_EQ(firstValue(rdbtest::ok(first.record("dst", 1))), 8);
  first.close();
  ASSERT_RDB_OK(second.compile(alternate));
  while (rdbtest::ok(second.step())) {}
  EXPECT_EQ(firstValue(rdbtest::ok(second.record("dst", 1))), 8);
}

// Katalog zastany bez znacznika nie daje prawa do nadpisania .desc ani danych.
TEST(embedEnginePlan, foreign_artifacts_are_preserved) {
  // covers: engine.engine.13~1
  writeSource("ownership_source.txt", {3, 4});
  auto engineOwner           = rdbtest::ok(rdb::embed::Engine::create());
  rdb::embed::Engine &engine = *engineOwner;
  const auto descriptor      = std::filesystem::path(engine.storageDir()) / "src.desc";
  std::ofstream(descriptor) << "{ a DOUBLE[1] }\n";
  const auto failure = refusalOf(engine, doublingPlan("ownership_source.txt"));
  ASSERT_TRUE(failure.has_value());
  EXPECT_EQ(failure->code(), rdb::Errc::Compile);
  EXPECT_FALSE(engine.hasPlan());
  std::ifstream input(descriptor);
  std::string content;
  std::getline(input, content);
  EXPECT_EQ(content, "{ a DOUBLE[1] }");
  EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(engine.storageDir()) / ".retractordb-embedded"));
  std::filesystem::remove(descriptor);
  ASSERT_RDB_OK(engine.compile(doublingPlan("ownership_source.txt")));
  while (rdbtest::ok(engine.step())) {}
  EXPECT_EQ(firstValue(rdbtest::ok(engine.record("dst", 1))), 8);
}

// RLIMIT_FSIZE ponizej dlugosci tresci znacznika: zapis czesciowy, potem EFBIG. Niepelny znacznik
// zostawal w katalogu i kazde nastepne przejecie konczylo sie Errc::Compile ("invalid ... marker").
TEST(embedStorageGuard, failed_marker_write_leaves_directory_claimable) {
  // covers: storageguard.storage-guard.14~1
  const std::string directory = rdbtest::ok(rdb::embed::temporaryStorageDirectory());
  rlimit saved{};
  ASSERT_EQ(::getrlimit(RLIMIT_FSIZE, &saved), 0);
  rlimit tight               = saved;
  tight.rlim_cur             = 4;
  const auto previousHandler = std::signal(SIGXFSZ, SIG_IGN);
  ASSERT_EQ(::setrlimit(RLIMIT_FSIZE, &tight), 0);
  const auto refused = rdb::embed::StorageGuard::create(directory, true);
  ASSERT_EQ(::setrlimit(RLIMIT_FSIZE, &saved), 0);
  std::signal(SIGXFSZ, previousHandler);

  ASSERT_RDB_ERROR(refused, rdb::Errc::IO);
  EXPECT_EQ(refused.error().err(), EFBIG);
  EXPECT_TRUE(std::filesystem::is_empty(directory));
  {
    const auto guard = rdbtest::ok(rdb::embed::StorageGuard::create(directory, true));
    EXPECT_TRUE(guard->ownsDirectory());
  }
  rdb::embed::removeTemporaryStorage(directory);
}

// Brak zrodla jest K4 zarowno w serwisie, jak i w silniku osadzonym (#488).
// Po poprawionym planie ta sama instancja pracuje dalej.
TEST(embedEnginePlan, missing_source_is_refused_with_the_original_errno) {
  // covers: engine.engine.8~1, engine.engine.15~2, engine.engine.22~1
  writeSource("ownership_source.txt", {3, 4});
  auto engineOwner           = rdbtest::ok(rdb::embed::Engine::create());
  rdb::embed::Engine &engine = *engineOwner;
  ASSERT_RDB_OK(engine.compile(doublingPlan("ownership_source.txt")));
  while (rdbtest::ok(engine.step())) {}
  for (const std::string source : {"engine_missing_source.txt", "engine_missing_dir/source.txt"}) {
    const auto refused = refusalOf(engine, doublingPlan(source));
    ASSERT_TRUE(refused.has_value()) << source;
    EXPECT_EQ(refused->code(), rdb::Errc::IO);
    EXPECT_EQ(refused->err(), ENOENT) << refused->message();
    EXPECT_NE(refused->message().find("source file does not exist"), std::string::npos) << refused->message();
    EXPECT_FALSE(engine.hasPlan());
  }
  ASSERT_RDB_OK(engine.compile(doublingPlan("ownership_source.txt")));
  ASSERT_TRUE(rdbtest::ok(engine.step()).has_value());
  EXPECT_EQ(firstValue(rdbtest::ok(engine.record("dst", 0))), 6);
}

// Blad w slocie wraca wartoscia i zatrzaskuje plan. Kolejne step() zachowuje
// kategorie, errno i przyczyne pierwszego bledu; odczyty dzialaja, compile() zaczyna od nowa.
TEST(embedEnginePlan, fault_in_a_slot_latches_the_plan) {
  // covers: engine.engine.22~1, engine.engine.23~1
  writeSource("plan_data.txt", {1, 2, 3});
  auto engineOwner           = rdbtest::ok(rdb::embed::Engine::create());
  rdb::embed::Engine &engine = *engineOwner;
  struct Fault {
    const char *hook;
    const char *value;
    rdb::Errc code;
    int err;
  };
  for (const Fault &fault :
       {Fault{"RDB_FAULT_ENV_IN_SLOT", "1", rdb::Errc::IO, EIO}, Fault{"RDB_FAULT_ERROR_IN_SLOT", "0", rdb::Errc::Logic, 0}}) {
    SCOPED_TRACE(fault.hook);
    ASSERT_RDB_OK(engine.compile(doublingPlan("plan_data.txt")));

    ASSERT_EQ(setenv(fault.hook, fault.value, 1), 0);
    const auto first = engine.step();
    ASSERT_EQ(unsetenv(fault.hook), 0);

    ASSERT_RDB_ERROR(first, fault.code, fault.hook);
    EXPECT_EQ(first.error().err(), fault.err);
    EXPECT_TRUE(engine.failed());
    EXPECT_FALSE(fatalErrorRaised.load()) << "blad zwrocony przez Result podniosl zatrzask uslugi";

    const auto latched = engine.step();
    ASSERT_RDB_ERROR(latched, fault.code, fault.hook);
    EXPECT_EQ(latched.error().err(), fault.err);
    EXPECT_RDB_OK(engine.recordCount("dst"));

    ASSERT_RDB_OK(engine.compile(doublingPlan("plan_data.txt")));
    EXPECT_FALSE(engine.failed());
    while (rdbtest::ok(engine.step())) {}
    EXPECT_EQ(rdbtest::ok(engine.recordCount("dst")), 3U);
  }
}

TEST(embedEnginePlan, shortest_input_eof_keeps_the_last_slot_and_stops_every_stream) {
  // covers: engine.engine.18~1, engine.engine.19~1, engine.engine.20~2
  writeSource("short_input.txt", {7});
  writeSource("long_input.txt", {10, 20, 30});
  auto engine = rdbtest::ok(rdb::embed::Engine::create());
  ASSERT_RDB_OK(
      engine->compile("DECLARE a INTEGER STREAM short_src, 1/2 TEXTFILE 'short_input.txt'\n"
                      "DECLARE b INTEGER STREAM long_src, 1/2 TEXTFILE 'long_input.txt'\n"
                      "SELECT a*2 STREAM short_dst FROM short_src\n"
                      "SELECT b*2 STREAM long_dst FROM long_src\n"));
  EXPECT_EQ(rdbtest::ok(engine->step()), std::optional<std::uint64_t>{0});
  EXPECT_TRUE(engine->endOfInput());
  EXPECT_EQ(engine->slotsDone(), 1U);
  EXPECT_EQ(engine->time(), boost::rational<std::int64_t>(1, 2));
  EXPECT_EQ(firstValue(rdbtest::ok(engine->record("short_dst", 0))), 14);
  EXPECT_EQ(firstValue(rdbtest::ok(engine->record("long_dst", 0))), 20);
  for (int i = 0; i < 3; ++i) {
    EXPECT_FALSE(rdbtest::ok(engine->step()));
    EXPECT_EQ(engine->slotsDone(), 1U);
    EXPECT_EQ(engine->time(), boost::rational<std::int64_t>(1, 2));
    EXPECT_EQ(rdbtest::ok(engine->recordCount("long_dst")), 1U);
  }
}

// #659: jednorekordowe zrodlo stalych z LOOP zawija sie przy untilEof dalej, wiec koniec wejscia
// wyznacza dopiero dluzsze zrodlo, a nie pierwszy okres stalych.
TEST(embedEnginePlan, loop_source_wraps_and_does_not_end_the_plan) {
  // covers: engine.engine.20~2
  writeSource("loop_const.txt", {7});
  writeSource("loop_signal.txt", {10, 20, 30});
  auto engine = rdbtest::ok(rdb::embed::Engine::create());
  ASSERT_RDB_OK(
      engine->compile("DECLARE a INTEGER STREAM coef, 1/2 TEXTFILE 'loop_const.txt' LOOP\n"
                      "DECLARE b INTEGER STREAM signal, 1/2 TEXTFILE 'loop_signal.txt'\n"
                      "SELECT a*2 STREAM coef_dst FROM coef\n"
                      "SELECT b*2 STREAM signal_dst FROM signal\n"));
  while (rdbtest::ok(engine->step())) {}
  EXPECT_TRUE(engine->endOfInput());
  EXPECT_EQ(rdbtest::ok(engine->recordCount("signal_dst")), 3U);
  ASSERT_EQ(rdbtest::ok(engine->recordCount("coef_dst")), 3U);
  for (std::uint64_t i = 0; i < 3; ++i)
    EXPECT_EQ(firstValue(rdbtest::ok(engine->record("coef_dst", i))), 14) << i;
}

TEST(embedEnginePlan, retained_boundaries_and_history_reads_do_not_consume_input) {
  // covers: engine.engine.26~2, engine.engine.27~1
  writeSource("history_input.txt", {3, 5, 7, 11});
  auto engine = rdbtest::ok(rdb::embed::Engine::create());
  ASSERT_RDB_OK(
      engine->compile("DECLARE a INTEGER STREAM src, 1 TEXTFILE 'history_input.txt'\n"
                      "SELECT a*2 STREAM ring FROM src VOLATILE\n"
                      "SELECT a*2 STREAM disk FROM src\n"));
  const std::vector<int> expected{6, 10, 14, 22};
  for (std::size_t i = 0; i < expected.size(); ++i) {
    ASSERT_TRUE(rdbtest::ok(engine->step()));
    EXPECT_EQ(rdbtest::ok(engine->retainedFrom("ring")), i);
    EXPECT_EQ(rdbtest::ok(engine->retainedFrom("disk")), 0U);
    EXPECT_EQ(firstValue(rdbtest::ok(engine->record("ring", i))), expected[i]);
    EXPECT_EQ(firstValue(rdbtest::ok(engine->record("disk", i))), expected[i]);
    if (i > 0) EXPECT_RDB_ERROR(engine->record("ring", i - 1), rdb::Errc::Config);
    EXPECT_RDB_ERROR(engine->record("ring", i + 1), rdb::Errc::Config);
    const auto oldest = rdbtest::ok(engine->retainedFrom("src"));
    const auto count  = rdbtest::ok(engine->recordCount("src"));
    ASSERT_GT(count, 0U);
    ASSERT_EQ(oldest, count - 1);
    const auto current  = rdbtest::ok(engine->record("src", oldest));
    const auto repeated = rdbtest::ok(engine->record("src", oldest));
    EXPECT_EQ(current.getItemVT(0), repeated.getItemVT(0));
    EXPECT_EQ(rdbtest::ok(engine->recordCount("src")), count);
    if (oldest > 0) EXPECT_RDB_ERROR(engine->record("src", oldest - 1), rdb::Errc::Config);
  }
}

// #742: segment usuniety przez RETENTION przesuwa granice, a licznik i indeksy zostaja.
TEST(embedEnginePlan, retained_from_follows_the_segments_removed_by_disk_retention) {
  // covers: engine.engine.26~2, engine.engine.27~1
  std::vector<int> values(50);
  std::iota(values.begin(), values.end(), 0);
  writeSource("retention_input.txt", values);
  auto engine = rdbtest::ok(rdb::embed::Engine::create());
  ASSERT_RDB_OK(
      engine->compile("DECLARE a INTEGER STREAM src, 1 TEXTFILE 'retention_input.txt'\n"
                      "SELECT a STREAM kept FROM src RETENTION 10 2\n"));
  const std::map<std::size_t, std::size_t> boundary{{1, 0}, {20, 0}, {21, 10}, {30, 10}, {31, 20}, {40, 20}};
  std::size_t oldest = 0;
  for (std::size_t count = 1; count <= 40; ++count) {
    ASSERT_TRUE(rdbtest::ok(engine->step()));
    if (const auto found = boundary.find(count); found != boundary.end()) oldest = found->second;
    ASSERT_EQ(rdbtest::ok(engine->recordCount("kept")), count);
    ASSERT_EQ(rdbtest::ok(engine->retainedFrom("kept")), oldest) << count;
    EXPECT_EQ(firstValue(rdbtest::ok(engine->record("kept", oldest))), static_cast<int>(oldest));
    EXPECT_EQ(firstValue(rdbtest::ok(engine->record("kept", count - 1))), static_cast<int>(count - 1));
    if (oldest > 0) EXPECT_RDB_ERROR(engine->record("kept", oldest - 1), rdb::Errc::Config, "retains only records");
  }
  const auto tail = rdbtest::ok(engine->project("kept", {0}, 20, 20));
  ASSERT_EQ(tail.size(), 20U);
  for (std::size_t row = 0; row < tail.size(); ++row)
    EXPECT_DOUBLE_EQ(tail[row], static_cast<double>(20 + row));
  EXPECT_RDB_ERROR(engine->project("kept", {0}, 19, 1), rdb::Errc::Config, "retains only records");
}

TEST(embedEnginePlan, failure_after_progress_preserves_results_and_close_clears_the_latch) {
  // covers: engine.engine.23~1, engine.engine.30~1
  writeSource("failed_input.txt", {2, 3, 5, 7});
  auto engine = rdbtest::ok(rdb::embed::Engine::create());
  ASSERT_RDB_OK(engine->compile(doublingPlan("failed_input.txt")));
  ASSERT_TRUE(rdbtest::ok(engine->step()));
  ASSERT_TRUE(rdbtest::ok(engine->step()));
  const auto time = engine->time();
  ASSERT_EQ(setenv("RDB_FAULT_ENV_IN_SLOT", "1", 1), 0);
  const auto refused = engine->step();
  ASSERT_EQ(unsetenv("RDB_FAULT_ENV_IN_SLOT"), 0);
  ASSERT_RDB_ERROR(refused, rdb::Errc::IO);
  ASSERT_TRUE(engine->failed());
  for (int i = 0; i < 2; ++i) {
    const auto latched = engine->step();
    ASSERT_RDB_ERROR(latched, refused.error().code(), refused.error().message());
    EXPECT_EQ(latched.error().err(), refused.error().err());
    EXPECT_TRUE(latched.error().message().contains("stopped at slot 2"));
    EXPECT_EQ(engine->slotsDone(), 2U);
    EXPECT_EQ(engine->time(), time);
    EXPECT_EQ(rdbtest::ok(engine->recordCount("dst")), 2U);
    EXPECT_EQ(firstValue(rdbtest::ok(engine->record("dst", 0))), 4);
    EXPECT_EQ(firstValue(rdbtest::ok(engine->record("dst", 1))), 6);
  }
  engine->close();
  EXPECT_FALSE(engine->failed());
  EXPECT_FALSE(engine->hasPlan());
  EXPECT_FALSE(engine->endOfInput());
  EXPECT_EQ(engine->slotsDone(), 0U);
  EXPECT_EQ(engine->time(), 0);
  ASSERT_RDB_OK(engine->compile(doublingPlan("failed_input.txt")));
  ASSERT_TRUE(rdbtest::ok(engine->step()));
  EXPECT_EQ(firstValue(rdbtest::ok(engine->record("dst", 0))), 4);
}

TEST(embedEnginePlan, preflight_refusal_preserves_previous_artifact_bytes) {
  // covers: engine.engine.6~1, engine.engine.11~2, engine.engine.16~1
  writeSource("preserved_input.txt", {2, 5});
  auto engine = rdbtest::ok(rdb::embed::Engine::create());
  ASSERT_RDB_OK(engine->compile(doublingPlan("preserved_input.txt")));
  while (rdbtest::ok(engine->step())) {}
  engine->close();
  std::vector<std::pair<std::filesystem::path, std::string>> saved;
  for (const auto &entry : std::filesystem::directory_iterator(engine->storageDir())) {
    if (!entry.is_regular_file()) continue;
    std::ifstream input(entry.path(), std::ios::binary);
    saved.emplace_back(entry.path(), std::string(std::istreambuf_iterator<char>(input), {}));
  }
  ASSERT_FALSE(saved.empty());
  EXPECT_RDB_ERROR(engine->compile(doublingPlan("missing_preserved_input.txt")), rdb::Errc::IO);
  EXPECT_FALSE(engine->hasPlan());
  for (const auto &[path, contents] : saved) {
    std::ifstream input(path, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(input), {}), contents) << path;
  }
  const auto inside = std::filesystem::path(engine->storageDir()) / "inside.txt";
  writeSource(inside.string(), {13});
  EXPECT_RDB_ERROR(engine->compile(doublingPlan(inside.string())), rdb::Errc::Compile, "source must be outside");
  EXPECT_TRUE(std::filesystem::exists(inside));
  ASSERT_RDB_OK(engine->compile(doublingPlan("preserved_input.txt")));
  ASSERT_TRUE(rdbtest::ok(engine->step()));
  EXPECT_EQ(firstValue(rdbtest::ok(engine->record("dst", 0))), 4);
}

TEST(embedEnginePlan, projection_and_record_copies_preserve_values_nulls_and_field_order) {
  // covers: engine.engine.25~1, engine.engine.27~1, engine.engine.28~1
  writeSource("projection_source.txt", {1, 2, 3});
  auto engine = rdbtest::ok(rdb::embed::Engine::create());
  ASSERT_RDB_OK(
      engine->compile("DECLARE a INTEGER STREAM src, 1 TEXTFILE 'projection_source.txt'\n"
                      "SELECT a, 1/(a-2) STREAM dst FROM src\n"));
  const auto *schema = rdbtest::ok(engine->schema("dst"));
  ASSERT_TRUE(rdbtest::ok(engine->step()));
  auto first = rdbtest::ok(engine->record("dst", 0));
  while (rdbtest::ok(engine->step())) {}
  EXPECT_EQ(rdbtest::ok(engine->schema("dst")), schema);
  EXPECT_EQ(firstValue(first), 1);
  first.setItem(0, 999);
  EXPECT_EQ(firstValue(rdbtest::ok(engine->record("dst", 0))), 1);
  const auto values = rdbtest::ok(engine->project("dst", {1, 0}, 0, 3));
  ASSERT_EQ(values.size(), 6U);
  EXPECT_DOUBLE_EQ(values[0], -1);
  EXPECT_DOUBLE_EQ(values[1], 1);
  EXPECT_TRUE(std::isnan(values[2]));
  EXPECT_DOUBLE_EQ(values[3], 2);
  EXPECT_DOUBLE_EQ(values[4], 1);
  EXPECT_DOUBLE_EQ(values[5], 3);
  EXPECT_RDB_ERROR(engine->project("dst", {0}, 3, 1), rdb::Errc::Config);
  EXPECT_RDB_ERROR(engine->project("dst", {-1}, 0, 1), rdb::Errc::Config);
  EXPECT_RDB_ERROR(engine->project("dst", {2}, 0, 1), rdb::Errc::Config);
  EXPECT_FALSE(rdbtest::ok(engine->record("dst", 1)).getItemVT(1).has_value());
  const auto oldest = rdbtest::ok(engine->retainedFrom("src"));
  const auto count  = rdbtest::ok(engine->recordCount("src"));
  if (oldest > 0) EXPECT_RDB_ERROR(engine->record("src", oldest - 1), rdb::Errc::Config);
  for (size_t i = oldest; i < count; ++i) {
    EXPECT_RDB_OK(engine->record("src", i));
    EXPECT_RDB_OK(engine->record("src", i));
  }
  EXPECT_EQ(rdbtest::ok(engine->recordCount("src")), count);
  ASSERT_RDB_OK(
      engine->compile("DECLARE a INTEGER STREAM src, 1 TEXTFILE 'projection_source.txt'\n"
                      "SELECT to_string(a:4) STREAM dst FROM src\n"));
  ASSERT_TRUE(rdbtest::ok(engine->step()));
  EXPECT_RDB_ERROR(engine->project("dst", {0}, 0, 1), rdb::Errc::Config);
}

TEST(embedEnginePlan, wrapping_and_close_reset_all_observable_state) {
  // covers: engine.engine.21~1, engine.engine.29~1, engine.engine.30~1
  writeSource("wrapping_source.txt", {1, 2});
  auto engine = rdbtest::ok(rdb::embed::Engine::create());
  ASSERT_RDB_OK(engine->compile(doublingPlan("wrapping_source.txt"), false));
  for (int i = 0; i < 8; ++i)
    ASSERT_TRUE(rdbtest::ok(engine->step()));
  EXPECT_FALSE(engine->endOfInput());
  EXPECT_EQ(rdbtest::ok(engine->recordCount("dst")), 8U);
  for (int i = 0; i < 8; ++i)
    EXPECT_EQ(firstValue(rdbtest::ok(engine->record("dst", i))), i % 2 == 0 ? 2 : 4);
  engine->close();
  engine->close();
  EXPECT_FALSE(engine->hasPlan());
  EXPECT_FALSE(engine->failed());
  EXPECT_FALSE(engine->endOfInput());
  EXPECT_EQ(engine->slotsDone(), 0U);
  EXPECT_EQ(engine->time(), 0);
  EXPECT_RDB_ERROR(engine->step(), rdb::Errc::Config);
  EXPECT_RDB_ERROR(engine->streams(), rdb::Errc::Config);
  EXPECT_RDB_ERROR(engine->schema("src"), rdb::Errc::Config);
  EXPECT_RDB_ERROR(engine->isDeclared("src"), rdb::Errc::Config);
  EXPECT_RDB_ERROR(engine->recordCount("src"), rdb::Errc::Config);
  EXPECT_RDB_ERROR(engine->retainedFrom("src"), rdb::Errc::Config);
  EXPECT_RDB_ERROR(engine->record("src", 0), rdb::Errc::Config);
  EXPECT_RDB_ERROR(engine->project("src", {0}, 0, 1), rdb::Errc::Config);
}

TEST(embedEngine, temporary_directory_is_kept_while_another_guard_owns_it) {
  // covers: engine.engine.4~1, engine.engine.5~1, storageguard.remove-temporary-storage.1~1
  auto engine          = rdbtest::ok(rdb::embed::Engine::create());
  const auto directory = engine->storageDir();
  engine->close();
  EXPECT_TRUE(std::filesystem::is_directory(directory));
  auto guard = rdbtest::ok(rdb::embed::StorageGuard::create(directory, true));
  engine.reset();
  EXPECT_TRUE(std::filesystem::is_directory(directory));
  guard.reset();
  rdb::embed::removeTemporaryStorage(directory);
  EXPECT_FALSE(std::filesystem::exists(directory));
}

TEST(embedEngine, invalid_configuration_creates_no_directory_and_user_directory_survives_destruction) {
  // covers: engine.engine.3~1, engine.engine.5~1
  namespace fs       = std::filesystem;
  const auto sandbox = fs::absolute("engine_create_tmp");
  fs::create_directory(sandbox);
  const std::string config = "engine_invalid_config.toml";
  std::ofstream(config) << "[broken";
  const std::optional<std::string> oldTmp =
      std::getenv("TMPDIR") ? std::optional<std::string>{std::getenv("TMPDIR")} : std::nullopt;
  ASSERT_EQ(setenv("TMPDIR", sandbox.c_str(), 1), 0);
  const auto refused = rdb::embed::Engine::create("", "", config);
  if (oldTmp)
    setenv("TMPDIR", oldTmp->c_str(), 1);
  else
    unsetenv("TMPDIR");
  EXPECT_RDB_ERROR(refused, rdb::Errc::Config);
  EXPECT_TRUE(fs::is_empty(sandbox));
  fs::remove(config);
  {
    auto engine = rdbtest::ok(rdb::embed::Engine::create(sandbox.string()));
    EXPECT_EQ(engine->storageDir(), sandbox.string());
  }
  EXPECT_TRUE(fs::is_directory(sandbox));
  fs::remove_all(sandbox);
}

// Przestarzala skladnia jest tu przedmiotem testu, dlatego wystepuje celowo.
TEST(embedEnginePlan, warnings_are_ordered_and_only_published_for_an_accepted_plan) {
  // covers: engine.engine.6~1, engine.engine.17~2
  writeSource("warning_source.txt", {1, 2});
  auto engine = rdbtest::ok(rdb::embed::Engine::create());
  const std::string deprecated =
      "DECLARE a INTEGER STREAM src, 1 FILE 'warning_source.txt'\n"
      "SELECT * STREAM mean FROM src.avg\n";
  ASSERT_RDB_OK(engine->compile(deprecated));
  ASSERT_EQ(engine->warnings().size(), 2U);
  EXPECT_TRUE(engine->warnings()[0].contains("line 1"));
  EXPECT_TRUE(engine->warnings()[0].contains("FILE"));
  EXPECT_TRUE(engine->warnings()[1].contains("src.avg"));
  // Za nimi idzie nazwa pola, ktora w 0.1.18 wskazywala inne pole (#738): `aa` zuzywalo tam numer 0.
  ASSERT_RDB_OK(engine->compile(deprecated +
                                "DECLARE v INTEGER, w INTEGER STREAM two, 1 TEXTFILE 'warning_source.txt'\n"
                                "SELECT * STREAM aa FROM src\nSELECT * STREAM z FROM two\nSELECT two_1 STREAM y FROM z\n"));
  ASSERT_EQ(engine->warnings().size(), 3U);
  EXPECT_TRUE(engine->warnings()[2].contains("'two_1' reads z[1]; release 0.1.18 read z[0]"));
  ASSERT_RDB_OK(engine->compile(doublingPlan("warning_source.txt")));
  EXPECT_TRUE(engine->warnings().empty());
  EXPECT_RDB_ERROR(engine->compile(deprecated + "SELECT * STREAM dst FROM unknown_source\n"), rdb::Errc::Compile);
  EXPECT_TRUE(engine->warnings().empty());
  EXPECT_FALSE(engine->hasPlan());
}

TEST(embedStorageGuard, claim_marker_canonical_paths_and_artifact_boundaries) {
  // covers: engine.engine.11~2, storageguard.storage-guard.1~1, storageguard.storage-guard.5~1, storageguard.storage-guard.6~1
  // covers: storageguard.storage-guard.8~1, storageguard.storage-guard.9~1
  namespace fs         = std::filesystem;
  const auto directory = fs::absolute("guard_contract");
  fs::remove_all(directory);
  fs::create_directory(directory);
  {
    auto reader = rdbtest::ok(rdb::embed::StorageGuard::create(directory.string(), false));
    EXPECT_FALSE(reader->ownsDirectory());
    EXPECT_EQ(reader->directory(), directory.string());
    EXPECT_TRUE(fs::is_empty(directory));
  }
  std::ofstream(directory / "foreign") << "keep";
  EXPECT_RDB_ERROR(rdb::embed::StorageGuard::create(directory.string(), true), rdb::Errc::Compile);
  EXPECT_TRUE(fs::exists(directory / "foreign"));
  fs::remove(directory / "foreign");
  {
    auto owner = rdbtest::ok(rdb::embed::StorageGuard::create(directory.string(), true));
    EXPECT_TRUE(owner->ownsDirectory());
    const auto marker = directory / ".retractordb-embedded";
    struct stat info{};
    ASSERT_EQ(stat(marker.c_str(), &info), 0);
    EXPECT_EQ(info.st_mode & 0777, 0600);
    std::ifstream input(marker);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(input), {}), "retractordb embedded storage v1\n");
    EXPECT_RDB_OK(owner->checkPath((directory / "data").string()));
    EXPECT_RDB_ERROR(owner->checkPath(directory.string()), rdb::Errc::Compile);
    EXPECT_RDB_ERROR(owner->checkPath(marker.string()), rdb::Errc::Compile);
    EXPECT_RDB_ERROR(owner->checkPath(directory.string() + "2/data"), rdb::Errc::Compile);
    fs::create_directory_symlink(directory.parent_path(), directory / "escape");
    EXPECT_RDB_ERROR(owner->checkPath((directory / "escape/data").string()), rdb::Errc::Compile);
  }
  EXPECT_TRUE(fs::exists(directory / ".retractordb-embedded"));
  fs::remove_all(directory);
}

TEST(embedStorageGuard, invalid_marker_links_and_contents_are_refused_without_mutation) {
  // covers: storageguard.storage-guard.7~1
  namespace fs         = std::filesystem;
  const auto directory = fs::absolute("guard_invalid_marker");
  fs::remove_all(directory);
  fs::create_directory(directory);
  const auto marker = directory / ".retractordb-embedded";
  std::ofstream(marker) << "wrong";
  EXPECT_RDB_ERROR(rdb::embed::StorageGuard::create(directory.string(), true), rdb::Errc::Compile);
  EXPECT_EQ(fs::file_size(marker), 5U);
  std::ofstream(marker) << "retractordb embedded storage v1\n";
  fs::create_hard_link(marker, directory / "alias");
  EXPECT_RDB_ERROR(rdb::embed::StorageGuard::create(directory.string(), true), rdb::Errc::Compile);
  fs::remove(directory / "alias");
  fs::rename(marker, directory / "target");
  fs::create_symlink("target", marker);
  EXPECT_RDB_ERROR(rdb::embed::StorageGuard::create(directory.string(), true), rdb::Errc::Compile);
  EXPECT_TRUE(fs::is_symlink(marker));
  fs::remove_all(directory);
}

//
// Wejscie z procesu gospodarza (#718). Kontrakt: rekordy podane przez pushRecords daja te same wyniki,
// co te same rekordy czytane z BINFILE. Testy grupy embedEngineInput wymagaja RDB_HOST_INPUT=ON,
// ale kompiluja sie w kazdym buildzie.
//

namespace {

class embedEngineInput : public ::testing::Test {
 protected:
  void SetUp() override {
    if (!RDB_HOST_INPUT) GTEST_SKIP() << "engine built with RDB_HOST_INPUT=OFF";
  }
};

using Bytes = std::vector<std::uint8_t>;

template <typename T>
void appendValue(Bytes &bytes, const T value) {
  const auto offset = bytes.size();
  bytes.resize(offset + sizeof(T));
  std::memcpy(bytes.data() + offset, &value, sizeof(T));
}

Bytes integers(const std::vector<int> &values) {
  Bytes bytes;
  for (const int value : values)
    appendValue(bytes, value);
  return bytes;
}

void writeBytes(const std::string &name, const Bytes &bytes) {
  std::ofstream(name, std::ios::binary)
      .write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

/// Pliki, ktore plan zostawil w katalogu wynikow, bez deskryptorow deklaracji: te roznia sie TYPE.
std::map<std::string, std::string> resultFiles(const rdb::embed::Engine &engine, const std::vector<std::string> &declared) {
  std::map<std::string, std::string> files;
  for (const auto &entry : std::filesystem::directory_iterator(engine.storageDir())) {
    const std::string name = entry.path().filename().string();
    if (std::ranges::any_of(declared, [&name](const auto &id) { return name == id + ".desc"; })) continue;
    std::ifstream input(entry.path(), std::ios::binary);
    files[name] = std::string(std::istreambuf_iterator<char>(input), {});
  }
  return files;
}

/// Plan bez pliku zrodlowego: sciezka nie istnieje, wiec kazda proba jej otwarcia konczy sie odmowa.
constexpr const char *kHostPlan =
    "DECLARE a INTEGER STREAM src, 1/2 BINFILE 'engine_no_such_file.bin'\nSELECT a*2 STREAM dst FROM src\n";

/// Dwa takty: slot slow wypada co trzeci slot fast.
constexpr const char *kTwoRates =
    "DECLARE a INTEGER STREAM fast, 1/2 BINFILE 'engine_no_such_file.bin'\n"
    "DECLARE b INTEGER STREAM slow, 3/2 BINFILE 'engine_no_such_file.bin'\n"
    "SELECT a*2 STREAM fast_dst FROM fast\n"
    "SELECT b*2 STREAM slow_dst FROM slow\n";

}  // namespace

// Bez opcji silnik odmawia calego planu, zamiast po cichu czytac plik. Plan bez inputs dziala jak dotad.
TEST(embedEnginePlan, inputs_need_the_build_option) {
  // covers: engine.engine.32~1, engine.engine.34~1
  writeSource("plan_data.txt", {1, 2});
  auto engine = rdbtest::ok(rdb::embed::Engine::create());
  if (RDB_HOST_INPUT) {
    EXPECT_RDB_OK(engine->compile(doublingPlan("plan_data.txt"), true, {"src"}));
  } else {
    EXPECT_RDB_ERROR(engine->compile(doublingPlan("plan_data.txt"), true, {"src"}), rdb::Errc::Config, "RDB_HOST_INPUT=ON");
    EXPECT_FALSE(engine->hasPlan());
  }

  ASSERT_RDB_OK(engine->compile(doublingPlan("plan_data.txt")));
  EXPECT_RDB_ERROR(engine->pushRecords("src", integers({1})), rdb::Errc::Config, "not one of the inputs");
  EXPECT_RDB_ERROR(engine->closeInput("src"), rdb::Errc::Config, "not one of the inputs");
  EXPECT_TRUE(engine->pendingInputs().empty());
  while (rdbtest::ok(engine->step())) {}
  EXPECT_EQ(rdbtest::ok(engine->recordCount("dst")), 2U);
}

// Praca krokowa: nastepny rekord powstaje z wyniku poprzedniego slotu, wiec slot k nie moze wymagac rekordu k+1.
TEST_F(embedEngineInput, a_slot_waits_for_its_record_and_then_runs) {
  // covers: engine.engine.31~1, engine.engine.35~1
  auto engine = rdbtest::ok(rdb::embed::Engine::create());
  for (const bool untilEof : {true, false}) {
    SCOPED_TRACE(untilEof ? "untilEof" : "endless");
    ASSERT_RDB_OK(engine->compile(kHostPlan, untilEof, {"src"}));
    EXPECT_TRUE(engine->pendingInputs().empty()) << "zaden slot jeszcze nie czeka";
    int value = 1;
    for (std::uint64_t slot = 0; slot < 5; ++slot) {
      const auto before = engine->time();
      for (int attempt = 0; attempt < 3; ++attempt) {
        EXPECT_FALSE(rdbtest::ok(engine->step()).has_value());
        EXPECT_EQ(engine->pendingInputs(), std::vector<std::string>{"src"});
        EXPECT_EQ(engine->slotsDone(), slot);
        EXPECT_EQ(engine->time(), before);
        EXPECT_EQ(rdbtest::ok(engine->recordCount("dst")), slot);
        EXPECT_FALSE(engine->failed());
        EXPECT_FALSE(engine->endOfInput());
      }
      ASSERT_RDB_OK(engine->pushRecords("src", integers({value})));
      EXPECT_TRUE(engine->pendingInputs().empty());
      EXPECT_EQ(rdbtest::ok(engine->step()), std::optional<std::uint64_t>{slot});
      EXPECT_EQ(engine->time(), boost::rational<std::int64_t>(static_cast<std::int64_t>(slot) + 1, 2));
      EXPECT_EQ(rdbtest::ok(engine->recordCount("src")), slot + 1) << "licznik deklaracji to zuzyte rekordy";
      const int result = firstValue(rdbtest::ok(engine->record("dst", slot)));
      EXPECT_EQ(result, value * 2);
      value = result + 1;
    }
  }
}

TEST_F(embedEngineInput, the_plan_ends_after_the_slot_of_the_last_record) {
  // covers: engine.engine.36~1
  auto engine = rdbtest::ok(rdb::embed::Engine::create());

  // Zamkniete przed ostatnim slotem: koniec widac od razu po nim, jak dla pliku.
  ASSERT_RDB_OK(engine->compile(kHostPlan, true, {"src"}));
  ASSERT_RDB_OK(engine->pushRecords("src", integers({5, 6})));
  ASSERT_RDB_OK(engine->closeInput("src"));
  EXPECT_TRUE(rdbtest::ok(engine->step()));
  EXPECT_FALSE(engine->endOfInput());
  EXPECT_TRUE(rdbtest::ok(engine->step()));
  EXPECT_TRUE(engine->endOfInput());
  EXPECT_FALSE(rdbtest::ok(engine->step()));
  EXPECT_EQ(engine->slotsDone(), 2U);
  EXPECT_RDB_ERROR(engine->pushRecords("src", integers({7})), rdb::Errc::Config, "closed");
  EXPECT_RDB_OK(engine->closeInput("src"));

  // Zamkniete, gdy nastepny slot juz czeka: ten sam stan koncowy i nikt juz na nic nie czeka.
  ASSERT_RDB_OK(engine->compile(kHostPlan, true, {"src"}));
  ASSERT_RDB_OK(engine->pushRecords("src", integers({5, 6})));
  while (rdbtest::ok(engine->step())) {}
  EXPECT_EQ(engine->pendingInputs(), std::vector<std::string>{"src"});
  ASSERT_RDB_OK(engine->closeInput("src"));
  EXPECT_TRUE(engine->endOfInput());
  EXPECT_TRUE(engine->pendingInputs().empty());
  EXPECT_FALSE(rdbtest::ok(engine->step()));
  EXPECT_EQ(engine->slotsDone(), 2U);
  EXPECT_EQ(rdbtest::ok(engine->recordCount("dst")), 2U);

  // Bez rekordow nie ma slotow; BINFILE daje tu jeden slot z NULL.
  ASSERT_RDB_OK(engine->compile(kHostPlan, true, {"src"}));
  ASSERT_RDB_OK(engine->closeInput("src"));
  EXPECT_TRUE(engine->endOfInput());
  EXPECT_FALSE(rdbtest::ok(engine->step()));
  EXPECT_EQ(engine->slotsDone(), 0U);
  EXPECT_EQ(engine->time(), 0);
  EXPECT_EQ(rdbtest::ok(engine->recordCount("dst")), 0U);
}

// Pusta kolejka wolnego strumienia moze znaczyc koniec danych, a wtedy plan mial sie skonczyc przed slotem 4.
// Szybki strumien nie wyprzedza wiec wolnego, choc w tym slocie go nie potrzebuje.
TEST_F(embedEngineInput, until_eof_waits_for_an_input_that_is_not_due) {
  // covers: engine.engine.35~1, engine.engine.36~1
  auto engine = rdbtest::ok(rdb::embed::Engine::create());
  ASSERT_RDB_OK(engine->compile(kTwoRates, true, {"fast", "slow"}));
  EXPECT_FALSE(rdbtest::ok(engine->step()));
  EXPECT_EQ(engine->pendingInputs(), (std::vector<std::string>{"fast", "slow"}));
  ASSERT_RDB_OK(engine->pushRecords("fast", integers({1, 2, 3, 4, 5, 6, 7})));
  EXPECT_FALSE(rdbtest::ok(engine->step()));
  EXPECT_EQ(engine->pendingInputs(), std::vector<std::string>{"slow"});

  ASSERT_RDB_OK(engine->pushRecords("slow", integers({10})));
  while (rdbtest::ok(engine->step())) {}
  EXPECT_EQ(engine->slotsDone(), 3U);
  EXPECT_EQ(engine->pendingInputs(), std::vector<std::string>{"slow"});

  ASSERT_RDB_OK(engine->pushRecords("slow", integers({20})));
  while (rdbtest::ok(engine->step())) {}
  EXPECT_EQ(engine->slotsDone(), 6U);
  ASSERT_RDB_OK(engine->closeInput("slow"));
  EXPECT_TRUE(engine->endOfInput());
  EXPECT_EQ(rdbtest::ok(engine->recordCount("fast_dst")), 6U);
  EXPECT_EQ(rdbtest::ok(engine->recordCount("slow_dst")), 2U);
}

TEST_F(embedEngineInput, an_endless_plan_waits_only_for_due_inputs_and_reads_null_after_close) {
  // covers: engine.engine.35~1, engine.engine.37~1
  auto engine = rdbtest::ok(rdb::embed::Engine::create());
  ASSERT_RDB_OK(engine->compile(kTwoRates, false, {"fast", "slow"}));
  ASSERT_RDB_OK(engine->pushRecords("fast", integers({1, 2, 3, 4})));
  while (rdbtest::ok(engine->step())) {}
  EXPECT_EQ(engine->slotsDone(), 2U) << "slow jest nalezny dopiero w trzecim slocie";
  EXPECT_EQ(engine->pendingInputs(), std::vector<std::string>{"slow"});

  ASSERT_RDB_OK(engine->closeInput("slow"));
  EXPECT_FALSE(engine->endOfInput());
  while (rdbtest::ok(engine->step())) {}
  EXPECT_EQ(engine->slotsDone(), 4U);
  EXPECT_EQ(engine->pendingInputs(), std::vector<std::string>{"fast"});
  ASSERT_EQ(rdbtest::ok(engine->recordCount("slow_dst")), 1U);
  EXPECT_FALSE(rdbtest::ok(engine->record("slow_dst", 0)).getItemVT(0).has_value());

  ASSERT_RDB_OK(engine->closeInput("fast"));
  for (int i = 0; i < 5; ++i)
    ASSERT_TRUE(rdbtest::ok(engine->step()));
  EXPECT_FALSE(engine->endOfInput());
  EXPECT_EQ(firstValue(rdbtest::ok(engine->record("fast_dst", 3))), 8);
  EXPECT_FALSE(rdbtest::ok(engine->record("fast_dst", 4)).getItemVT(0).has_value());
}

TEST_F(embedEngineInput, compile_refuses_inputs_it_cannot_serve) {
  // covers: engine.engine.9~2, engine.engine.31~1
  auto engine = rdbtest::ok(rdb::embed::Engine::create());
  for (const std::string name : {"nosuch", "dst", ":STORAGE", ""}) {
    EXPECT_RDB_ERROR(engine->compile("STORAGE '.'\n" + std::string(kHostPlan), true, {name}), rdb::Errc::Config,
                     "'" + name + "' is not a declared stream");
    EXPECT_FALSE(engine->hasPlan());
  }
  for (const std::string option : {"LOOP", "HOLD", "DISPOSABLE"}) {
    EXPECT_RDB_ERROR(engine->compile("DECLARE a INTEGER STREAM src, 1 BINFILE 'engine_no_such_file.bin' " + option +
                                         "\nSELECT a STREAM dst FROM src\n",
                                     true, {"src"}),
                     rdb::Errc::Compile, option);
  }
  // Rekord 4 B i bajt bitow NULL.
  EXPECT_RDB_ERROR(engine->compile(kHostPlan, true, {"src"}, 4), rdb::Errc::Config, "smaller than one record");
  EXPECT_RDB_OK(engine->compile(kHostPlan, true, {"src"}, 5));
  // Wejscie z listy nie zwalnia pozostalych deklaracji z kontroli zrodla.
  EXPECT_RDB_ERROR(engine->compile(kTwoRates, true, {"fast"}), rdb::Errc::IO, "stream 'slow'");
  EXPECT_RDB_ERROR(engine->compile("DECLARE a INTEGER STREAM src, 1 DEVICE '/dev/null'\n"
                                   "DECLARE b INTEGER STREAM other, 1 BINFILE 'engine_no_such_file.bin'\n"
                                   "SELECT a STREAM dst FROM src\n",
                                   true, {"other"}),
                   rdb::Errc::Compile, "DEVICE");
}

TEST_F(embedEngineInput, refused_push_changes_nothing) {
  // covers: engine.engine.29~1, engine.engine.34~1, engine.engine.38~1
  auto engine = rdbtest::ok(rdb::embed::Engine::create());
  EXPECT_RDB_ERROR(engine->pushRecords("src", integers({1})), rdb::Errc::Config, "no plan");
  EXPECT_RDB_ERROR(engine->closeInput("src"), rdb::Errc::Config, "no plan");
  EXPECT_RDB_ERROR(engine->inputRoom("src"), rdb::Errc::Config, "no plan");
  EXPECT_TRUE(engine->pendingInputs().empty());

  ASSERT_RDB_OK(engine->compile(kHostPlan, true, {"src"}, 3 * 5));
  EXPECT_EQ(rdbtest::ok(engine->inputRoom("src")), 3U);
  EXPECT_RDB_ERROR(engine->inputRoom("dst"), rdb::Errc::Config, "not one of the inputs");
  ASSERT_RDB_OK(engine->pushRecords("src", integers({1, 2})));
  EXPECT_EQ(rdbtest::ok(engine->inputRoom("src")), 1U);
  EXPECT_RDB_ERROR(engine->pushRecords("nosuch", integers({1})), rdb::Errc::Config, "no stream 'nosuch'");
  EXPECT_RDB_ERROR(engine->pushRecords("dst", integers({1})), rdb::Errc::Config, "not one of the inputs");
  EXPECT_RDB_ERROR(engine->pushRecords("src", Bytes(5, 0)), rdb::Errc::Config, "stream 'src'");
  EXPECT_RDB_ERROR(engine->pushRecords("src", integers({1}), Bytes(2, 0)), rdb::Errc::Config, "NULL mask");
  const auto full = engine->pushRecords("src", integers({3, 4}));
  ASSERT_RDB_ERROR(full, rdb::Errc::Config, "do not fit");
  EXPECT_EQ(full.error().err(), ENOBUFS);
  EXPECT_FALSE(engine->failed());

  // Po slocie ten sam blok przechodzi.
  EXPECT_TRUE(rdbtest::ok(engine->step()));
  EXPECT_EQ(rdbtest::ok(engine->inputRoom("src")), 2U);
  ASSERT_RDB_OK(engine->pushRecords("src", integers({3, 4})));
  EXPECT_EQ(rdbtest::ok(engine->inputRoom("src")), 0U);
  EXPECT_TRUE(rdbtest::ok(engine->step()));
  ASSERT_RDB_OK(engine->closeInput("src"));
  EXPECT_EQ(rdbtest::ok(engine->inputRoom("src")), 0U) << "zamkniete wejscie nie przyjmuje, choc miejsce jest";
  while (rdbtest::ok(engine->step())) {}
  EXPECT_EQ(rdbtest::ok(engine->project("dst", {0}, 0, 4)), (std::vector<double>{2, 4, 6, 8}));
}

// Tekst planu zostaje ten sam co dla uslugi: kazdy rodzaj zrodla, takze sciezka, ktorej tu nie ma,
// i sciezka wewnatrz katalogu wynikow.
TEST_F(embedEngineInput, the_source_path_of_the_plan_is_not_used) {
  // covers: engine.engine.31~1
  auto engine            = rdbtest::ok(rdb::embed::Engine::create());
  const auto inside      = std::filesystem::path(engine->storageDir()) / "inside.bin";
  const std::string body = "SELECT a+1 STREAM dst FROM src\n";
  for (const std::string source :
       {std::string("BINFILE 'engine_no_such_file.bin'"), std::string("TEXTFILE 'engine_no_such_file.txt'"),
        std::string("DEVICE '/dev/engine_no_such_device' TIMEOUT 0.5"), std::string("DEVICE '/dev/zero'"),
        "BINFILE '" + inside.string() + "'"}) {
    SCOPED_TRACE(source);
    ASSERT_RDB_OK(engine->compile("DECLARE a INTEGER STREAM src, 1 " + source + "\n" + body, true, {"src"}));
    ASSERT_RDB_OK(engine->pushRecords("src", integers({41})));
    ASSERT_RDB_OK(engine->closeInput("src"));
    while (rdbtest::ok(engine->step())) {}
    EXPECT_EQ(firstValue(rdbtest::ok(engine->record("dst", 0))), 42);
    EXPECT_FALSE(std::filesystem::exists(inside));
    std::ifstream input(std::filesystem::path(engine->storageDir()) / "src.desc");
    const std::string descriptor(std::istreambuf_iterator<char>(input), {});
    EXPECT_TRUE(descriptor.contains("TYPE HOST")) << descriptor;
  }
}

// Kolejka nalezy do planu: rekordy podane staremu planowi nie przechodza do nowego.
TEST_F(embedEngineInput, compile_and_close_drop_the_queues) {
  // covers: engine.engine.30~1, engine.engine.31~1
  writeSource("plan_data.txt", {50});
  auto engine = rdbtest::ok(rdb::embed::Engine::create());
  ASSERT_RDB_OK(engine->compile(kHostPlan, true, {"src"}));
  ASSERT_RDB_OK(engine->pushRecords("src", integers({1, 2, 3})));
  ASSERT_RDB_OK(engine->closeInput("src"));
  ASSERT_RDB_OK(engine->compile(kHostPlan, true, {"src"}));
  EXPECT_FALSE(rdbtest::ok(engine->step()));
  EXPECT_EQ(engine->pendingInputs(), std::vector<std::string>{"src"});
  engine->close();
  EXPECT_TRUE(engine->pendingInputs().empty());

  // Ten sam katalog, ta sama nazwa strumienia, tym razem z pliku.
  ASSERT_RDB_OK(engine->compile(doublingPlan("plan_data.txt")));
  while (rdbtest::ok(engine->step())) {}
  EXPECT_EQ(rdbtest::ok(engine->project("dst", {0}, 0, 1)), std::vector<double>{100});
}

// NULL z maski liczy sie jak NULL z TEXTFILE, a wartosc podana pod maska nie zostawia sladu w plikach.
TEST_F(embedEngineInput, masked_fields_equal_null_tokens_of_a_text_source) {
  // covers: engine.engine.33~1
  const std::string plan =
      "DECLARE a INTEGER, b DOUBLE, c INTEGER[2] STREAM src, 1 TEXTFILE 'engine_null_source.txt'\n"
      "SELECT * STREAM copy FROM src\n"
      "SELECT a+1, b*2, c[1] STREAM calc FROM src\n"
      "SELECT MIN(a : 2) STREAM low FROM src\n";
  std::ofstream("engine_null_source.txt") << "1 1.5 2 3\nNULL 2.5 4 5\n3 NULL 6 7\nNULL NULL 8 9\n";
  auto fromFile = rdbtest::ok(rdb::embed::Engine::create());
  ASSERT_RDB_OK(fromFile->compile(plan));
  while (rdbtest::ok(fromFile->step())) {}
  EXPECT_EQ(fromFile->slotsDone(), 4U);

  Bytes records;
  for (const auto &[a, b, c] :
       {std::tuple{1, 1.5, 2}, std::tuple{-77, 2.5, 4}, std::tuple{3, -77.0, 6}, std::tuple{-77, -77.0, 8}}) {
    appendValue(records, a);
    appendValue(records, b);
    appendValue(records, c);
    appendValue(records, c + 1);
  }
  auto fromHost = rdbtest::ok(rdb::embed::Engine::create());
  ASSERT_RDB_OK(fromHost->compile(plan, true, {"src"}));
  ASSERT_RDB_OK(fromHost->pushRecords("src", records, Bytes{0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 1, 0}));
  ASSERT_RDB_OK(fromHost->closeInput("src"));
  while (rdbtest::ok(fromHost->step())) {}
  EXPECT_EQ(fromHost->slotsDone(), 4U);
  EXPECT_FALSE(rdbtest::ok(fromHost->record("calc", 1)).getItemVT(0).has_value());

  fromFile->close();
  fromHost->close();
  const auto expected = resultFiles(*fromFile, {"src"});
  EXPECT_TRUE(expected.contains("calc"));
  EXPECT_EQ(resultFiles(*fromHost, {"src"}), expected);
}

namespace {

struct Source {
  std::string id;
  std::string fields;
  std::string interval;
  std::size_t recordSize;
  Bytes records;
  std::size_t given{0};
  bool closed{false};
};

/// Operatory wielotaktowe z it_device_timeout-run, okna i wyrazenia nad czterema zrodlami.
std::string equivalencePlan(const std::vector<Source> &sources, const std::string &option) {
  std::string plan;
  for (const auto &source : sources)
    plan += "DECLARE " + source.fields + " STREAM " + source.id + ", " + source.interval + " BINFILE 'engine_eq_" + source.id +
            ".bin'" + option + "\n";
  return plan +
         "SELECT * STREAM o_plain FROM src\n"
         "SELECT * STREAM o_sumf FROM src+fast\n"
         "SELECT * STREAM o_sums FROM src+slow\n"
         "SELECT * STREAM o_hashf FROM src#fast\n"
         "SELECT * STREAM o_hashs FROM slow#src\n"
         "SELECT * STREAM o_sub FROM src-2\n"
         "SELECT * STREAM o_shift FROM src>2\n"
         "SELECT * STREAM o_win FROM src@(1,3)\n"
         "SELECT * STREAM o_dehash FROM (src#slow)&1\n"
         "SELECT * STREAM o_wide FROM wide\n"
         "SELECT wide[1]*2, src[0] STREAM o_mixed FROM wide+src\n"
         "SELECT MIN(fast[0] : 3), MAX(fast[0] : 5) STREAM o_reduce FROM fast\n";
}

/// Zrodla o losowej dlugosci i tresci, zapisane takze do plikow.
std::vector<Source> randomSources(std::mt19937 &random) {
  std::vector<Source> sources{
      {.id = "src", .fields = "a INTEGER", .interval = "1", .recordSize = 4, .records = {}},
      {.id = "fast", .fields = "b INTEGER", .interval = "1/2", .recordSize = 4, .records = {}},
      {.id = "slow", .fields = "c INTEGER", .interval = "3/2", .recordSize = 4, .records = {}},
      {.id = "wide", .fields = "d INTEGER, e DOUBLE, f STRING[3]", .interval = "2/3", .recordSize = 15, .records = {}}};
  for (auto &source : sources) {
    const std::size_t count = 1 + (random() % 30);
    for (std::size_t i = 0; i < count; ++i) {
      appendValue(source.records, static_cast<int>(random() % 2000) - 1000);
      if (source.id != "wide") continue;
      appendValue(source.records, random() % 7 == 0 ? std::numeric_limits<double>::quiet_NaN() : (random() % 1000) / 8.0);
      for (int letter = 0; letter < 3; ++letter)
        appendValue(source.records, static_cast<char>('a' + (random() % 26)));
    }
    writeBytes("engine_eq_" + source.id + ".bin", source.records);
  }
  return sources;
}

/// Losowy przeplot: bloki od jednego do siedmiu rekordow, zamkniecie zaraz po ostatnim bloku albo
/// dowolnie pozniej, kroki po kilka naraz.
void driveAtRandom(rdb::embed::Engine &engine, std::vector<Source *> inputs, std::mt19937 &random, const std::uint64_t slots) {
  while (!engine.endOfInput() && engine.slotsDone() < slots) {
    if (random() % 2 == 0) {
      auto &source = *inputs[random() % inputs.size()];
      if (source.closed) continue;
      const std::size_t left = (source.records.size() / source.recordSize) - source.given;
      if (left > 0) {
        const std::size_t block = std::min<std::size_t>(left, 1 + (random() % 7));
        ASSERT_RDB_OK(engine.pushRecords(
            source.id, std::span(source.records).subspan(source.given * source.recordSize, block * source.recordSize)));
        source.given += block;
        if (block < left || random() % 2 == 0) continue;
      }
      ASSERT_RDB_OK(engine.closeInput(source.id));
      source.closed = true;
      continue;
    }
    for (std::uint64_t left = 1 + (random() % 4); left > 0 && engine.slotsDone() < slots; --left) {
      const auto before = engine.slotsDone();
      if (rdbtest::ok(engine.step())) continue;
      ASSERT_EQ(engine.slotsDone(), before);
      ASSERT_NE(engine.endOfInput(), !engine.pendingInputs().empty()) << "nullopt znaczy koniec albo brak danych";
      break;
    }
  }
}

}  // namespace

// Glowna zasada kontraktu: losowe dlugosci, podzial na bloki, przeplot wywolan i podzial zrodel na
// podawane przez host i czytane z pliku nie zmieniaja ani bajtu wyniku.
TEST_F(embedEngineInput, pushed_records_give_the_same_results_as_binfile) {
  // covers: engine.engine.33~1, engine.engine.36~1, engine.engine.37~1
  for (unsigned seed = 1; seed <= 24; ++seed) {
    const bool untilEof = seed % 2 == 0;
    SCOPED_TRACE("seed " + std::to_string(seed) + (untilEof ? ", untilEof" : ", endless"));
    std::mt19937 random(seed);
    auto sources = randomSources(random);
    // Plik bez zawijania daje po koncu rekordy NULL - to samo, co wejscie po closeInput().
    const std::string plan    = equivalencePlan(sources, untilEof ? "" : " ONESHOT");
    const std::uint64_t slots = untilEof ? std::numeric_limits<std::uint64_t>::max() : 40;

    auto fromFile = rdbtest::ok(rdb::embed::Engine::create());
    ASSERT_RDB_OK(fromFile->compile(plan, untilEof));
    while (fromFile->slotsDone() < slots && rdbtest::ok(fromFile->step())) {}

    std::vector<Source *> inputs;
    std::vector<std::string> names;
    std::vector<std::string> declared;
    const unsigned chosen = 1 + (random() % 15);
    for (std::size_t i = 0; i < sources.size(); ++i) {
      declared.push_back(sources[i].id);
      if ((chosen >> i & 1U) == 0) continue;
      inputs.push_back(&sources[i]);
      names.push_back(sources[i].id);
      std::filesystem::remove("engine_eq_" + sources[i].id + ".bin");
    }
    auto fromHost = rdbtest::ok(rdb::embed::Engine::create());
    ASSERT_RDB_OK(fromHost->compile(plan, untilEof, names));
    ASSERT_NO_FATAL_FAILURE(driveAtRandom(*fromHost, inputs, random, slots));

    EXPECT_EQ(fromHost->slotsDone(), fromFile->slotsDone());
    EXPECT_EQ(fromHost->time(), fromFile->time());
    EXPECT_EQ(fromHost->endOfInput(), fromFile->endOfInput());
    EXPECT_EQ(fromHost->endOfInput(), untilEof);

    fromFile->close();
    fromHost->close();
    const auto expected = resultFiles(*fromFile, declared);
    const auto actual   = resultFiles(*fromHost, declared);
    ASSERT_TRUE(expected.contains("o_hashf") && !expected.at("o_hashf").empty());
    ASSERT_EQ(actual.size(), expected.size());
    for (const auto &[name, contents] : expected) {
      ASSERT_TRUE(actual.contains(name)) << name;
      EXPECT_TRUE(actual.at(name) == contents)
          << name << ": " << actual.at(name).size() << " B, oczekiwane " << contents.size() << " B";
    }
  }
}
