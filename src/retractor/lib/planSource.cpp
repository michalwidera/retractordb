#include "planSource.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <format>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <system_error>
#include <tuple>

#include <spdlog/spdlog.h>

#include "persistentCounter.hpp"
#include "rdb/accessorFactory.hpp"
#include "rdb/descriptorIO.hpp"
#include "rdb/storageRotation.hpp"
#include "rdb/storageShadow.hpp"
#include "RQLParser.hpp"

namespace {

void dropArtifactFile(const std::filesystem::path &artifact_filename) {
  std::error_code ec;  // przeciazenia z error_code: blad stat() to "pliku nie widac", nie wyjatek
  if (std::filesystem::exists(artifact_filename, ec)) {
    std::filesystem::remove(artifact_filename, ec);
    if (ec) {
      SPDLOG_WARN("Failed to remove file {}: {}", artifact_filename.string(), ec.message());
    }
  }
}

/// Typ magazynu rozstrzygamy DOKLADNIE tak, jak zrobi to wykonanie: `VOLATILE` wpisuje `TYPE` do
/// deskryptora (query::descriptorStorage), a ten w rdb::storage::attachStorage wygrywa z polityka
/// z klauzuli `STORAGE`.
bool isMemoryStream(const query &q) { return ((q.policy.second != 0) ? q.policy.first : q.storage_policy) == "MEMORY"; }

/// Plik danych, ktorego segmentem retencji `<nazwa>_segment_N` albo cieniem segmentu jest @p file. Nullopt,
/// a nie pusty napis, gdy to nie segment: `FILE 'katalog/'` ma pusta nazwe danych i pasowalby do kazdego pliku.
std::optional<std::string_view> segmentedFile(std::string_view file) {
  constexpr std::string_view kSegment = "_segment_";
  constexpr std::string_view kShadow  = ".shadow";
  if (file.ends_with(kShadow)) file.remove_suffix(kShadow.size());
  const auto at = file.rfind(kSegment);
  if (at == std::string_view::npos) return std::nullopt;
  const std::string_view number = file.substr(at + kSegment.size());
  if (number.empty() || !std::ranges::all_of(number, [](unsigned char c) { return std::isdigit(c) != 0; })) return std::nullopt;
  return file.substr(0, at);
}

/// Pliki, ktore rosna przy pliku danych @p data, bez segmentow retencji.
std::array<std::string, 4> storeFamily(const std::string &data) {
  const std::string meta = data + ".meta";
  return {data, data + ".shadow", meta, rdb::storageShadow::metaShadowFilePath(meta)};
}

/// Istniejace pliki magazynu wezla: wszystko, co rosnie przy pliku danych `<nazwa>` (FILE albo id -
/// regula streamInstance): sam plik z cieniem, indeks .meta z cieniem i segmenty retencji
/// `<nazwa>_segment_N` z cieniami (nazwy jak w fagrp.cc i faccposixshd.cc). Bez deskryptora.
/// Do 2026-09-27 start kasowal tylko `<id>`, `<id>.desc` i `<id>.meta`: stare segmenty wracaly do
/// groupFile pod swieze metadane (FatalError "record count mismatch" przy drugim starcie strumienia z
/// `RETENTION c s`), a pliki posrednich wezlow rosly miedzy restartami.
std::vector<std::string> storeFiles(const std::filesystem::path &dir, const query &q) {
  const std::filesystem::path data = dir / (q.filename.empty() ? q.id : q.filename);
  std::vector<std::string> retVal;
  for (const std::string &file : storeFamily(data.string())) {
    std::error_code ignored;  // blad stat() to "pliku nie widac", jak w dropArtifactFile()
    if (std::filesystem::exists(file, ignored)) retVal.push_back(file);
  }

  const std::string name             = data.filename().string();
  const std::filesystem::path parent = data.parent_path().empty() ? std::filesystem::path(".") : data.parent_path();
  // Petla z increment(ec), nie range-for: operator++ iteratora katalogu zglasza blad odczytu
  // katalogu wyjatkiem, a tu ma on tylko zakonczyc sprzatanie.
  std::error_code ec;
  for (std::filesystem::directory_iterator it(parent, ec), end; !ec && it != end; it.increment(ec))
    if (segmentedFile(it->path().filename().string()) == name) retVal.push_back(it->path().string());
  return retVal;
}

/// Nazwa pliku do porownan. Bez wielkosci liter, jak rdzen pliku DO DUMP: na systemie plikow nieczulym na nia
/// (domyslnie macOS) to jeden plik, a poprawnosc planu nie moze zalezec od hosta.
std::string keyOf(std::string path) {
  std::ranges::transform(path, path.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return path;
}

/// Pliki wynikow, ktorym koniec sesji nada nazwe archiwum, bez segmentow retencji -> strumien.
using RotatedFiles = std::map<std::string, const query *>;

/// Strumien, ktorego archiwum o numerze co najmniej @p first nazywa sie jak plik @p key; nullptr, gdy takiego nie ma.
const query *archivedStream(const RotatedFiles &rotated, const std::string &key, const int first) {
  const auto archived = rdb::parseArchiveName(key);
  if (!archived || archived->number < first) return nullptr;
  if (const auto it = rotated.find(archived->file); it != rotated.end()) return it->second;
  if (const auto data = segmentedFile(archived->file))
    if (const auto it = rotated.find(std::string(*data)); it != rotated.end()) return it->second;
  return nullptr;
}

/// Kolizja plikow w planie: plik, ktory napisze wezel z listy (pusta = caly plan), ma juz innego
/// wlasciciela - wezel, zrodlo deklaracji albo licznik rotacji. Pusty napis, gdy kolizji nie ma. Wezel
/// wynikowy odpowiada za cala rodzine z segmentami, bo cala kasuje clearStore(), takze gdy plan nie ma
/// RETENTION. Zrodlo jest tylko czytane, wiec dwie deklaracje moga je dzielic.
///
/// Z licznikiem rotacji kolizja jest takze nazwa archiwum ktoregos z wynikow (#740). Zrodlo wolno czytac z archiwum
/// sesji wczesniejszej niz @p session, czyli numer najblizszego archiwum; nullopt, gdy tego numeru nie da sie odczytac.
std::string fileConflict(const qTree &plan, const std::filesystem::path &dir, const std::vector<std::string> &streamNames,
                         const std::string &counterFile, const std::optional<int> session) {
  std::map<std::string, std::string> owners;    // plik -> wlasciciel w postaci do komunikatu
  std::map<std::string, std::string> stores;    // plik danych -> wlasciciel, do ktorego naleza tez segmenty
  std::map<std::string, std::string> segments;  // plik danych -> wlasciciel pliku o nazwie jego segmentu
  const auto own = [&](const std::string &key, const std::string &owner) {
    owners.emplace(key, owner);
    if (const auto data = segmentedFile(key)) segments.emplace(*data, owner);
  };
  const auto ownerOf = [&](const std::string &key) -> const std::string * {
    if (const auto it = owners.find(key); it != owners.end()) return &it->second;
    if (const auto data = segmentedFile(key))
      if (const auto it = stores.find(std::string(*data)); it != stores.end()) return &it->second;
    return nullptr;
  };

  const std::filesystem::path base = absolutePathOf(dir.empty() ? "." : dir.string());
  // Katalog rozwiazany, ostatni czlon nie: sprzatanie usuwa dowiazanie, a nie plik, na ktory ono wskazuje.
  const auto dataFile = [&](const query &q) {
    if (q.filename.empty()) return (base / q.id).string();
    const std::filesystem::path file = dir / q.filename;
    const std::string parent         = file.parent_path().string();
    return (std::filesystem::path(absolutePathOf(parent.empty() ? "." : parent)) / file.filename()).string();
  };
  // Pary (nazwa do komunikatu, klucz porownania) plikow, ktore wezel zapisuje.
  const auto written = [&](const query &q) {
    std::vector<std::pair<std::string, std::string>> files;
    files.emplace_back((dir / (q.id + ".desc")).string(), keyOf((base / (q.id + ".desc")).string()));
    if (q.isDeclaration()) return files;
    const auto shown = storeFamily((dir / (q.filename.empty() ? q.id : q.filename)).string());
    const auto keys  = storeFamily(keyOf(dataFile(q)));
    for (std::size_t i = 0; i < shown.size(); ++i)
      files.emplace_back(shown[i], keys[i]);
    return files;
  };
  const auto listed = [&](const query &q) { return streamNames.empty() || std::ranges::contains(streamNames, q.id); };

  if (!counterFile.empty()) own(keyOf(absolutePathOf(counterFile)), "the rotation counter");
  for (const auto &q : plan) {
    if (q.isCompilerDirective()) continue;
    const std::string owner = std::format("in use by stream '{}'", q.id);
    if (q.isDeclaration()) own(keyOf(absolutePathOf(q.filename)), owner);
    if (listed(q)) continue;
    for (const auto &[shown, key] : written(q))
      own(key, owner);
    if (!q.isDeclaration()) stores.emplace(keyOf(dataFile(q)), owner);
  }

  for (const auto &q : plan) {
    if (q.isCompilerDirective() || !listed(q)) continue;
    const std::string owner = std::format("in use by stream '{}'", q.id);
    for (const auto &[shown, key] : written(q)) {
      if (const std::string *other = ownerOf(key)) return std::format("stream '{}': file '{}' is {}", q.id, shown, *other);
      own(key, owner);
    }
    if (q.isDeclaration()) continue;
    const std::string data = keyOf(dataFile(q));
    if (const auto it = segments.find(data); it != segments.end())
      return std::format("stream '{}': a retention segment of file '{}' is {}", q.id,
                         (dir / (q.filename.empty() ? q.id : q.filename)).string(), it->second);
    stores.emplace(data, owner);
  }

  if (counterFile.empty()) return {};
  RotatedFiles rotated;
  for (const auto &q : plan)
    if (!q.isCompilerDirective() && !q.isDeclaration() && !isMemoryStream(q))
      for (const std::string &file : storeFamily(keyOf(dataFile(q))))
        rotated.emplace(file, &q);
  if (const query *stream = archivedStream(rotated, keyOf(absolutePathOf(counterFile)), 0); stream != nullptr && listed(*stream))
    return std::format("the rotation counter file '{}' is named like a rotation archive of stream '{}'", counterFile,
                       stream->id);
  for (const auto &q : plan) {
    if (q.isCompilerDirective()) continue;
    // Plik zapisywany koliduje z kazdym numerem: start kasuje go albo przenosi, wiec niszczy takze stare archiwum.
    for (const auto &[shown, key] : written(q))
      if (const query *stream = archivedStream(rotated, key, 0); stream != nullptr && (listed(q) || listed(*stream)))
        return std::format("stream '{}': file '{}' is named like a rotation archive of stream '{}'", q.id, shown, stream->id);
    if (!q.isDeclaration() || !session) continue;
    if (const query *stream = archivedStream(rotated, keyOf(absolutePathOf(q.filename)), *session);
        stream != nullptr && (listed(q) || listed(*stream)))
      return std::format(
          "stream '{}': source '{}' is named like a rotation archive of stream '{}' that is still to be written (the next one "
          "gets number {}); rename the source, or raise the number in the counter file if this is an archive of an earlier "
          "session",
          q.id, q.filename, stream->id, *session);
  }
  return {};
}

/// Numery, ktore nosza juz archiwa wynikow planu, takze te bez pliku pod nazwa robocza.
std::set<int> archivedNumbers(const qTree &plan, const std::filesystem::path &dir) {
  std::map<std::filesystem::path, RotatedFiles> directories;
  for (const auto &q : plan) {
    if (q.isCompilerDirective() || q.isDeclaration() || isMemoryStream(q)) continue;
    const std::filesystem::path data   = dir / (q.filename.empty() ? q.id : q.filename);
    const std::filesystem::path parent = data.parent_path().empty() ? std::filesystem::path(".") : data.parent_path();
    for (const std::string &file : storeFamily(keyOf(data.filename().string())))
      directories[parent].emplace(file, &q);
  }

  std::set<int> numbers;
  for (const auto &[directory, rotated] : directories) {
    std::error_code ec;  // jak w storeFiles(): blad odczytu katalogu konczy tylko szukanie
    for (std::filesystem::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
      const std::string name = keyOf(it->path().filename().string());
      if (const auto archived = rdb::parseArchiveName(name); archived && archivedStream(rotated, name, 0) != nullptr)
        numbers.insert(archived->number);
    }
  }
  return numbers;
}

/// Numer przerwanej sesji, dopoki nie nalezy do zadnego archiwum tych plikow; inaczej numer zarezerwowany
/// na nowo, az do wolnego. Sesja, ktorej plikow nie zarchiwizowano, nie zostawila `.old` o swoim numerze,
/// wiec zajety numer znaczy, ze pliki powstaly pozniej - w planie bez :ROTATION.
rdb::Result<> archiveStores(const std::vector<std::string> &files, const int previousSession, const std::string &counterFile) {
  if (files.empty()) return {};
  RDB_TRY_ASSIGN(const int number, PersistentCounter::freeArchiveNumber(files, previousSession, counterFile));
  RDB_TRY(rdb::archiveStorageFiles(files, number));
  SPDLOG_INFO("Archived {} file(s) of an unfinished session as .old{}", files.size(), number);
  return {};
}

/// Pliki poprzedniego przebiegu dla jednego wezla wynikowego. Pod :ROTATION magazyn plikowy idzie na
/// liste do archiwum, a jego .desc zostaje - zgodnosc z planem sprawdza wczesniej checkKeptStores().
/// Strumien MEMORY danych na dysku nie ma, a jego .desc i .meta to konfiguracja POPRZEDNIEGO przebiegu:
/// magazyn bierze TYPE i RETMEMORY z wczytanego .desc, nie z planu. Do 2026-09-27 rotacja nie kasowala
/// niczego, wiec .desc zapisany przed 108a5e94 (bez RETMEMORY) przywracal pierscien bez granicy.
void clearStore(const std::filesystem::path &dir, const query &q, const bool rotation, std::vector<std::string> &toArchive) {
  std::vector<std::string> files = storeFiles(dir, q);
  if (rotation && !isMemoryStream(q)) {
    std::ranges::move(files, std::back_inserter(toArchive));
    return;
  }
  dropArtifactFile(dir / (q.id + ".desc"));
  for (const auto &file : files)
    dropArtifactFile(file);
}

/// Wartosc pierwszego pola konfiguracyjnego danego rodzaju (TYPE, REF); pusta, gdy go nie ma.
std::string configField(const rdb::Descriptor &descriptor, const rdb::descFld kind) {
  const auto it = std::ranges::find_if(descriptor, [kind](const auto &item) { return item.rtype == kind; });
  return (it == descriptor.end()) ? std::string{} : it->rname;
}

/// Czy oba zapisy maja na kazdej pozycji pole tego samego typu i rozmiaru. Nazwy sie nie licza: silnik nadaje je z planu,
/// a `.desc` moze pochodzic sprzed zmiany nazwy zrodla.
bool sameDataFields(rdb::Descriptor planned, rdb::Descriptor kept) {
  return std::ranges::equal(planned.dataFields(), kept.dataFields(), [](const rdb::rField &a, const rdb::rField &b) {
    return a.rtype == b.rtype && a.rlen * a.rarray == b.rlen * b.rarray && rdb::flatElementCount(a) == rdb::flatElementCount(b);
  });
}

/// `.desc` deklaracji zapisany przed #346 dla zwyklego pliku binarnego: wtedy kazde zrodlo
/// nietekstowe dostawalo TYPE DEVICE, teraz taki plik ma TYPE BINFILE. Poza typem plik musi
/// sie zgadzac z planem we wszystkim - REF i slotach - bo tylko wtedy jest to ten sam
/// strumien zapisany starsza nazwa typu, a nie inne zrodlo.
bool isLegacyBinaryDescriptor(const rdb::Descriptor &planned, const rdb::Descriptor &kept) {
  return configField(kept, rdb::TYPE) == "DEVICE" && configField(planned, rdb::TYPE) == "BINFILE" &&
         configField(kept, rdb::REF) == configField(planned, rdb::REF) && planned == kept;
}

/// Konfiguracja magazynu w postaci, w jakiej operator zapisalby ja w planie.
std::string describeStore(const std::string &type, const rdb::retention_t &retention) {
  if (retention.noRetention()) return std::format("STORAGE {} without RETENTION", type);
  return std::format("STORAGE {} RETENTION {} {}", type, retention.capacity, retention.segments);
}

rdb::Refusal checkDescriptorPath(const std::filesystem::path &path, bool &exists) {
  struct stat info{};
  if (::lstat(path.c_str(), &info) == 0) {
    exists = true;
    if (!S_ISREG(info.st_mode) && !S_ISLNK(info.st_mode))
      return {.cls = rdb::ErrorClass::Plan, .message = std::format("descriptor file '{}' is not a regular file", path.string())};
    return {};
  }
  const int err = errno;
  exists        = false;
  if (err == ENOENT) return {};
  return {.cls     = rdb::ErrorClass::Environment,
          .message = std::format("cannot inspect descriptor file '{}': {}", path.string(), std::strerror(err)),
          .err     = err};
}

rdb::Refusal checkTextFields(const rdb::Descriptor &descriptor, const std::string &stream) {
  for (const auto &field : descriptor) {
    if (field.rlen == 0) continue;
    switch (field.rtype) {
      case rdb::BYTE:
      case rdb::INTEGER:
      case rdb::UINT:
      case rdb::FLOAT:
      case rdb::DOUBLE:
      case rdb::STRING:
        break;
      default:
        return {.cls     = rdb::ErrorClass::Plan,
                .message = std::format("TEXTFILE stream '{}': unsupported field type {} for field '{}'", stream,
                                       descriptor.fieldTypeName(field.rname), field.rname)};
    }
  }
  return {};
}

}  // namespace

PlanSource parsePlanText(qTree &plan, const std::string &text, std::string_view sourceFile) {
  PlanSource retVal;
  std::istringstream source(text);
  // Numer wiersza idzie do parsera, bo tylko tutaj wiadomo, w ktorym miejscu pliku stoi
  // instrukcja: parser dostaje ja wyjeta z kontekstu i sam liczylby od jedynki.
  std::vector<std::string> statementKeywords;
  // Stale LET (#440) obowiazuja w kolejnych instrukcjach tego samego planu i nigdzie dalej.
  RqlConstants constants;
  for (const auto &[stmt, firstLine] : readLogicalLines(source)) {
    auto [status, first_keyword, stream_name] = parserRQLString(plan, stmt, statementKeywords, firstLine, sourceFile, constants);
    if (status != "OK") {
      retVal.status = status;
      return retVal;
    }
    // Regula nie tworzy strumienia. Instancja rodziny nie ma w wykazie wlasnego wiersza, wiec z nazwa z `ON ch$1`
    // `xqry -t` podawaloby tresc reguly jako zapytanie tego strumienia (#760).
    retVal.lines.emplace_back(first_keyword == "RULE" ? std::string{} : stream_name, stmt);
  }
  // Ostrzezenie, nie blad (#440, O2): nieuzyta stala nie zmienia planu, ale zwykle znaczy literowke.
  // Zmienna VAR (#531) dostaje to samo ostrzezenie.
  std::vector<std::tuple<size_t, std::string, bool>> unused;
  for (const auto &[name, constant] : constants)
    if (!constant.used) unused.emplace_back(constant.line, name, constant.variable.has_value());
  std::ranges::sort(unused);
  for (const auto &[line, name, variable] : unused)
    retVal.warnings.push_back(
        std::format("line {}: {} ?{} is declared but never used", line, variable ? "variable" : "constant", name));
  return retVal;
}

rdb::Result<> dropStalePlanArtifacts(const qTree &plan) {
  // Model liczy baze indeksu logicznego dla strumienia pustego, wiec zaden magazyn wynikowy nie moze
  // otworzyc sie z rekordami. Zwykle zamkniecie sesji :ROTATION samo oddaje pliki do archiwum; na
  // miejscu zostaja po sesji zabitej albo po planie, ktory tej dyrektywy jeszcze nie mial (#707).
  //
  // Wezly bierzemy z planu, nie z linii zapisu: tylko plan zna instancje generatora (`cell$0`..)
  // i wezly posrednie, ktore kompilator wydzielil z wyrazen - ich pliki do 2026-09-27 zostawaly.
  const auto directive            = std::ranges::find_if(plan, [](const auto &it) { return it.id == ":ROTATION"; });
  const bool rotation             = directive != plan.end();
  const std::filesystem::path dir = planStorageDir(plan, {});
  std::vector<std::string> toArchive;
  for (const auto &q : plan) {
    if (q.isCompilerDirective()) continue;
    if (q.isDeclaration()) {
      // Magazyn bierze TYPE z wczytanego `.desc`, nie z planu, wiec dawny TYPE DEVICE zwyklego
      // pliku binarnego (sprzed #346) musi zniknac, zanim magazyn go przeczyta. Deklaracja nie
      // ma w katalogu magazynu zadnych danych - `.desc` zapisze sie od nowa z planu.
      // checkDescriptorFiles() przepuszcza wylacznie ten przypadek.
      // Bez error_code `exists` rzuca filesystem_error (np. EACCES), a rdzen nie obsluguje wyjatkow. Blad
      // sprawdzenia zostawia `.desc` - kontrola deskryptorow przy otwarciu magazynu zglosi go z przyczyna.
      const std::filesystem::path descFile = dir / (q.id + ".desc");
      std::error_code ec;
      rdb::Descriptor kept;
      if (std::filesystem::exists(descFile, ec) && rdb::tryLoadDescriptorFile(descFile.string(), kept).message.empty() &&
          isLegacyBinaryDescriptor(query(q).descriptorStorage(), kept)) {
        SPDLOG_INFO("Stream {}: replacing pre-#346 TYPE DEVICE in {} with TYPE BINFILE", q.id, descFile.string());
        dropArtifactFile(descFile);
      }
      continue;
    }
    clearStore(dir, q, rotation, toArchive);
  }
  if (!rotation) return {};
  // Pliku licznika, ktorego nie da sie odczytac, nie zgadujemy: create() ponizej zglosi przyczyne.
  RDB_TRY(archiveStores(toArchive, PersistentCounter::read(directive->filename).value - 1, directive->filename));

  // Nowa sesja zapisze archiwa pod numerem z licznika. Zajety jest, gdy ktos skasowal albo cofnal licznik lub polozyl w
  // katalogu plik o takiej nazwie (#740). Wszystkie zajete numery mija jeden zapis, bo kazdy to dwa fsync.
  const PersistentCounter::Reading counter = PersistentCounter::read(directive->filename);
  if (counter.state != PersistentCounter::Reading::State::Missing && counter.state != PersistentCounter::Reading::State::Value)
    return {};
  const std::set<int> taken = archivedNumbers(plan, dir);
  int next                  = counter.value;
  while (taken.contains(next))
    ++next;
  if (next == counter.value) return {};
  SPDLOG_INFO("Rotation numbers {}..{} are used by existing archives; the session gets {}", counter.value, next - 1, next);
  return PersistentCounter::skipTo(directive->filename, next);
}

rdb::Result<> dropStaleAdHocArtifacts(const qTree &plan, const std::string_view storageDir,
                                      const std::vector<std::string> &streamNames, const PersistentCounter *session) {
  if (streamNames.empty()) return {};  // dla fileConflict pusta lista znaczy caly plan
  const std::filesystem::path dir = storageDir;
  // Magistrala porownuje pliki tylko MIEDZY instancjami, wiec `FILE` moze wskazac plik, na ktorym wlasnie
  // pracuje ten plan. Bez tej odmowy sprzatanie skasowaloby dane zywego strumienia albo jego zrodlo.
  // getAdHoc() sprawdza to juz przed importem (checkPlanStorage); tu ostatni raz przed kasowaniem.
  if (std::string conflict = fileConflict(plan, dir, streamNames, session == nullptr ? std::string{} : session->filename(),
                                          session == nullptr ? std::optional<int>{} : session->getCount());
      !conflict.empty())
    return rdb::fail(rdb::Errc::Config, std::move(conflict));

  std::vector<std::string> toArchive;
  for (const auto &q : plan)
    if (!q.isCompilerDirective() && !q.isDeclaration() && std::ranges::contains(streamNames, q.id))
      clearStore(dir, q, session != nullptr, toArchive);
  if (session == nullptr) return {};
  return archiveStores(toArchive, session->getCount() - 1, session->filename());
}

rdb::Refusal checkKeptStores(qTree &plan, const std::string_view defaultStorageDir,
                             const std::vector<std::string> &streamNames) {
  if (std::ranges::none_of(plan, [](const auto &it) { return it.id == ":ROTATION"; })) return {};
  const std::filesystem::path dir = planStorageDir(plan, defaultStorageDir);
  for (auto &q : plan) {
    if (q.isDeclaration() || q.isCompilerDirective() || isMemoryStream(q)) continue;
    if (!streamNames.empty() && std::ranges::find(streamNames, q.id) == streamNames.end()) continue;
    const std::filesystem::path descFile = dir / (q.id + ".desc");
    bool exists                          = false;
    if (const auto error = checkDescriptorPath(descFile, exists); !error.message.empty()) return error;
    if (!exists) continue;

    // Ta sama regula co rdb::storage::attachStorage: TYPE z wczytanego .desc wygrywa, bez niego
    // obowiazuje STORAGE z planu.
    rdb::Descriptor kept;
    if (const auto error = rdb::tryLoadDescriptorFile(descFile.string(), kept); !error.message.empty()) return error;
    const auto keptType     = kept.storagePolicy().first.empty() ? q.storage_policy : kept.storagePolicy().first;
    const auto keptStore    = describeStore(keptType, kept.retention());
    const auto plannedStore = describeStore(q.storageType(), q.descriptorStorage().retention());
    if (keptStore == plannedStore) continue;
    return {.cls = rdb::ErrorClass::Plan,
            .message =
                std::format("Stream '{}' keeps its files under ROTATION, but {} was written with {} and the plan asks for {}: "
                            "put {} back in the plan, or remove the stream's files to start it afresh",
                            q.id, descFile.string(), keptStore, plannedStore, keptStore)};
  }
  return {};
}

rdb::Refusal checkDescriptorFiles(qTree &plan, const std::string_view defaultStorageDir,
                                  const std::vector<std::string> &streamNames) {
  const bool rotation             = std::ranges::any_of(plan, [](const auto &q) { return q.id == ":ROTATION"; });
  const std::filesystem::path dir = planStorageDir(plan, defaultStorageDir);
  for (auto &q : plan) {
    if (q.isCompilerDirective()) continue;
    // Start planu i import ad-hoc kasuja pliki wynikow bez ROTATION i MEMORY, zanim otworza magazyn (clearStore),
    // wiec ich `.desc` niczego nie przesadza. Do #707 import je zachowywal i badal kazdy z nich (#473).
    if (!q.isDeclaration() && (!rotation || isMemoryStream(q))) continue;
    if (!streamNames.empty() && std::ranges::find(streamNames, q.id) == streamNames.end()) continue;
    const std::filesystem::path descFile = dir / (q.id + ".desc");
    bool exists                          = false;
    if (const auto error = checkDescriptorPath(descFile, exists); !error.message.empty()) return error;
    if (!exists) continue;

    rdb::Descriptor kept;
    if (const auto error = rdb::tryLoadDescriptorFile(descFile.string(), kept); !error.message.empty()) return error;
    const std::string keptType = configField(kept, rdb::TYPE);
    if (!keptType.empty() && !(q.isDeclaration() ? rdb::isDeclaredType(keptType) : rdb::isWritableType(keptType)))
      return {.cls     = rdb::ErrorClass::Plan,
              .message = std::format("storage: unsupported storage type '{}' in '{}' for stream '{}'", keptType,
                                     descFile.string(), q.id)};
    if (keptType == "TEXTSOURCE")
      if (const auto error = checkTextFields(kept, q.id); !error.message.empty()) return error;
    // Kierunek jak w rdb::verifyDescriptorMatch (plan == plik): Descriptor::operator== jest asymetryczny.
    // Wynik potrzebuje wiecej: programy pol zapisuja do rekordu o ukladzie z `.desc`, po jednej wartosci na wpis i w typie
    // z planu. Szerszy typ planu albo tablica w pliku konczyly silnik na pierwszym rekordzie (#707).
    const rdb::Descriptor planned = q.descriptorStorage();
    if (planned != kept || (!q.isDeclaration() && !sameDataFields(planned, kept)))
      return {.cls = rdb::ErrorClass::Plan, .message = "storage: descriptor schema mismatch in '" + descFile.string() + "'"};
    if (!q.isDeclaration()) {
      // Plan nie daje SELECT-owi REF, wiec REF w jego `.desc` przenioslby zapis wyniku w miejsce,
      // ktorego plan nie zna (#278). rdb::storage odmowi tego samego, ale dopiero po starcie.
      if (const std::string keptRef = configField(kept, rdb::REF); !keptRef.empty())
        return {.cls     = rdb::ErrorClass::Plan,
                .message = std::format(
                    "stream '{}': {} moves the stream's data file to '{}', which the plan does not do; remove {} to start "
                    "the stream afresh",
                    q.id, descFile.string(), keptRef, descFile.string())};
      continue;
    }
    if (isLegacyBinaryDescriptor(planned, kept)) continue;

    // operator== porownuje tylko sloty danych, a magazyn bierze TYPE i REF z wczytanego `.desc`.
    // Do #346 zmiana sciezki albo rodzaju zrodla w planie przechodzila wiec po cichu: plan wskazywal
    // `w.txt`, a silnik czytal `v.txt` sprzed zmiany. Teraz to odmowa przed startem.
    const std::string plannedType = configField(planned, rdb::TYPE);
    if (keptType != plannedType)
      return {
          .cls     = rdb::ErrorClass::Plan,
          .message = std::format("stream '{}': {} was written for TYPE {} and the plan declares TYPE {}; remove {} to start the "
                                 "stream afresh",
                                 q.id, descFile.string(), keptType, plannedType, descFile.string())};
    const std::string keptRef    = configField(kept, rdb::REF);
    const std::string plannedRef = configField(planned, rdb::REF);
    if (keptRef != plannedRef)
      return {
          .cls     = rdb::ErrorClass::Plan,
          .message = std::format("stream '{}': {} was written for source '{}' and the plan reads '{}'; remove {} to start the "
                                 "stream afresh",
                                 q.id, descFile.string(), keptRef, plannedRef, descFile.string())};
  }
  return {};
}

rdb::Refusal checkDeclaredSources(const qTree &plan, const std::vector<std::string> &streamNames) {
  for (const auto &q : plan) {
    if (q.isCompilerDirective() || !q.isDeclaration()) continue;
    if (!streamNames.empty() && std::ranges::find(streamNames, q.id) == streamNames.end()) continue;
    if (q.kind == sourceKind::host) continue;  // rekordy podaje host, wiec sciezki z planu nikt nie otwiera (#718)

    const auto descriptor  = query(q).descriptorStorage();
    const std::string type = configField(descriptor, rdb::TYPE);
    if (type == "TEXTSOURCE")
      if (const auto error = checkTextFields(descriptor, q.id); !error.message.empty()) return error;
    struct stat info{};
    if (::stat(q.filename.c_str(), &info) != 0) {
      const int err = errno;
      if (err == ENOENT || err == ENOTDIR)
        return {.cls     = rdb::ErrorClass::Environment,
                .message = std::format("stream '{}': source file does not exist: {} ({})", q.id, q.filename, std::strerror(err)),
                .err     = err};
      return {.cls     = rdb::ErrorClass::Environment,
              .message = std::format("cannot inspect source '{}' for stream '{}': {}", q.filename, q.id, std::strerror(err)),
              .err     = err};
    }
    const std::string mismatch = rdb::sourceKindMismatch(type, q.filename, info.st_mode);
    if (mismatch.empty()) {
      // Kontrola przed usuwaniem wynikow, bez probnego otwierania urzadzenia (#488).
      if (::access(q.filename.c_str(), R_OK) != 0) {
        const int err = errno;
        return {.cls     = rdb::ErrorClass::Environment,
                .message = std::format("cannot read source '{}' for stream '{}': {}", q.filename, q.id, std::strerror(err)),
                .err     = err};
      }
      continue;
    }
    if (!q.isDeprecatedFile) return {.cls = rdb::ErrorClass::Plan, .message = std::format("stream '{}': {}", q.id, mismatch)};

    // Forma przestarzala: autor napisal FILE, wiec komunikat mowi, jakie slowo wybrala regula
    // i jakie pasuje do tego, co lezy pod sciezka. Inaczej FIFO spoza /dev konczylo sie
    // odmowa nazywajaca BINFILE, ktorego w planie nie ma.
    std::error_code ec;
    const auto fileType = std::filesystem::status(q.filename, ec).type();
    std::string fit;
    if (fileType == std::filesystem::file_type::character || fileType == std::filesystem::file_type::fifo)
      fit = "DEVICE";
    else if (fileType == std::filesystem::file_type::regular)
      fit = "BINFILE or TEXTFILE";
    std::string hint = std::format("deprecated FILE resolved this path as {}", sourceKindKeyword(q.kind));
    if (!fit.empty()) hint += std::format("; declare it with {}", fit);
    return {.cls = rdb::ErrorClass::Plan, .message = std::format("stream '{}': {} ({})", q.id, mismatch, hint)};
  }
  return {};
}

CounterCheck checkRotationCounter(const qTree &plan) {
  const std::string path = planCounterPath(plan);
  if (path.empty()) return {};
  const PersistentCounter::Reading reading = PersistentCounter::read(path);
  switch (reading.state) {
    case PersistentCounter::Reading::State::Missing:
    case PersistentCounter::Reading::State::Value:
      return {};
    case PersistentCounter::Reading::State::Unreadable:
      return {.environment = true,
              .refusal     = std::format("rotation counter file '{}' cannot be read ({})", path, reading.detail)};
    case PersistentCounter::Reading::State::Invalid:
      break;
  }
  return {.refusal = std::format(
              "rotation counter file '{}' is unreadable ({}); repair the file (an integer from 0 to INT_MAX-1), or delete it - "
              "rotation then starts from the lowest number not used by an existing .old<N> archive",
              path, reading.detail)};
}

std::vector<std::string> deprecatedFileWarnings(const qTree &plan, const std::vector<std::string> &streamNames) {
  std::vector<const query *> deprecated;
  for (const auto &q : plan)
    if (q.isDeprecatedFile && (streamNames.empty() || std::ranges::find(streamNames, q.id) != streamNames.end()))
      deprecated.push_back(&q);
  std::ranges::sort(deprecated, {}, &query::declarationLine);

  std::vector<std::string> retVal;
  retVal.reserve(deprecated.size());
  for (const query *q : deprecated)
    retVal.push_back(std::format("line {}: DECLARE {}: FILE '{}' is deprecated, resolved as {}", q->declarationLine, q->id,
                                 q->filename, sourceKindKeyword(q->kind)));
  return retVal;
}

std::vector<std::string> deviceTimeoutWarnings(const qTree &plan, const std::optional<double> configured,
                                               const std::vector<std::string> &streamNames) {
  std::vector<const query *> late;
  for (const auto &q : plan) {
    if (q.kind != sourceKind::device) continue;
    if (!streamNames.empty() && std::ranges::find(streamNames, q.id) == streamNames.end()) continue;
    if (effectiveDeviceTimeout(q, configured, false).seconds > boost::rational_cast<double>(q.rInterval)) late.push_back(&q);
  }
  std::ranges::sort(late, {}, &query::declarationLine);

  std::vector<std::string> retVal;
  for (const query *q : late) {
    const auto timeout = effectiveDeviceTimeout(*q, configured, false);
    retVal.push_back(
        std::format("line {}: DECLARE {}: TIMEOUT {} s ({}) is longer than the interval {} s; waiting overruns the slot",
                    q->declarationLine, q->id, timeout.seconds, timeout.origin, boost::rational_cast<double>(q->rInterval)));
  }
  return retVal;
}

std::vector<std::string> deviceTimeoutReport(const qTree &plan, const std::optional<double> configured, const bool noClock,
                                             const std::vector<std::string> &streamNames) {
  std::vector<std::string> retVal;
  for (const auto &q : plan) {
    if (q.kind != sourceKind::device) continue;
    if (!streamNames.empty() && std::ranges::find(streamNames, q.id) == streamNames.end()) continue;
    const auto timeout = effectiveDeviceTimeout(q, configured, noClock);
    retVal.push_back(std::format("DEVICE stream '{}': effective TIMEOUT {} s ({})", q.id, timeout.seconds, timeout.origin));
  }
  return retVal;
}

std::vector<std::string> planStreamNames(const qTree &plan) {
  std::vector<std::string> retVal;
  for (const auto &q : plan)
    if (!q.isCompilerDirective()) retVal.push_back(q.id);
  return retVal;
}

std::string absolutePathOf(const std::string &path) {
  if (path.empty()) return {};
  std::error_code ec;
  const auto absolute = std::filesystem::absolute(std::filesystem::path(path), ec);
  if (ec) return path;
  const auto canonical = std::filesystem::weakly_canonical(absolute, ec);
  return ec ? absolute.string() : canonical.string();
}

std::string planStorageDir(const qTree &plan, const std::string_view defaultStorageDir) {
  std::string retVal(defaultStorageDir);
  for (const auto &q : plan)
    if (q.id == ":STORAGE") retVal = q.filename;
  return retVal;
}

std::vector<std::string> planStorePaths(const qTree &plan, const std::string_view defaultStorageDir) {
  const std::string storageDir = planStorageDir(plan, defaultStorageDir);

  std::vector<std::string> retVal;
  for (const auto &q : plan) {
    if (q.isCompilerDirective()) continue;
    if (q.isDeclaration()) continue;

    if (isMemoryStream(q)) continue;

    // Ta sama regula, co w streamInstance: `FILE` zastepuje nazwe zapytania nazwa pliku.
    const std::string storageName = q.filename.empty() ? q.id : q.filename;
    std::string path              = absolutePathOf((std::filesystem::path(storageDir) / storageName).string());

    // Plan, ktory sam kieruje dwa strumienie do jednego pliku, odrzuca checkFileOwners(). Roszczenie
    // przy starcie liczy sie po tej kontroli, ale odsiew przed dostarczeniem planu do uslugi - przed nia,
    // a duplikat zajalby wpis w slocie i niczego nie wniosl: porownanie idzie tylko miedzy instancjami.
    if (std::ranges::find(retVal, path) == retVal.end()) retVal.push_back(std::move(path));
  }
  return retVal;
}

rdb::Refusal checkStorageDirectory(const qTree &plan, const std::string_view defaultStorageDir) {
  if (std::ranges::none_of(plan, [](const auto &q) { return !q.isCompilerDirective(); })) return {};
  std::string dir = planStorageDir(plan, defaultStorageDir);
  if (dir.empty()) return {};
  while (dir.size() > 1 && dir.back() == std::filesystem::path::preferred_separator)
    dir.pop_back();
  struct stat info{};
  if (::stat(dir.c_str(), &info) != 0) {
    const int err = errno;
    if (err == ENOENT)
      return {.cls     = rdb::ErrorClass::Plan,
              .message = std::format("storage: directory '{}' from the STORAGE directive does not exist ({}); "
                                     "RetractorDB does not create it - run 'mkdir -p {}' first",
                                     dir, absolutePathOf(dir), dir),
              .err     = err};
    return {
        .cls     = err == ENOTDIR ? rdb::ErrorClass::Plan : rdb::ErrorClass::Environment,
        .message = std::format("storage: cannot inspect directory '{}' from the STORAGE directive: {}", dir, std::strerror(err)),
        .err     = err};
  }
  if (!S_ISDIR(info.st_mode))
    return {.cls     = rdb::ErrorClass::Plan,
            .message = std::format("storage: path '{}' from the STORAGE directive exists but is not a directory", dir),
            .err     = ENOTDIR};
  return {};
}

rdb::Refusal checkFileOwners(const qTree &plan, const std::string_view defaultStorageDir,
                             const std::vector<std::string> &streamNames, std::optional<int> session) {
  const std::string counterFile = planCounterPath(plan);
  if (!counterFile.empty() && !session) {
    // Wadliwy licznik zglosi checkRotationCounter(); bez numeru nie wiadomo, ktore archiwa sa juz zapisane.
    const PersistentCounter::Reading counter = PersistentCounter::read(counterFile);
    if (counter.state == PersistentCounter::Reading::State::Missing || counter.state == PersistentCounter::Reading::State::Value)
      session = counter.value;
  }
  return {.cls     = rdb::ErrorClass::Plan,
          .message = fileConflict(plan, planStorageDir(plan, defaultStorageDir), streamNames, counterFile, session)};
}

rdb::Refusal checkPlanStorage(qTree &plan, const std::string_view defaultStorageDir, const std::vector<std::string> &streamNames,
                              const std::optional<int> session) {
  if (const auto error = checkStorageDirectory(plan, defaultStorageDir); !error.message.empty()) return error;
  if (const auto error = checkFileOwners(plan, defaultStorageDir, streamNames, session); !error.message.empty()) return error;
  if (const auto error = checkKeptStores(plan, defaultStorageDir, streamNames); !error.message.empty()) return error;
  if (const auto error = checkDescriptorFiles(plan, defaultStorageDir, streamNames); !error.message.empty()) return error;
  if (const auto error = checkDeclaredSources(plan, streamNames); !error.message.empty()) return error;
  return checkOutputFilesOpenable(plan, defaultStorageDir, streamNames);
}

rdb::Refusal checkOutputFilesOpenable(const qTree &plan, const std::string_view defaultStorageDir,
                                      const std::vector<std::string> &streamNames) {
  const std::filesystem::path dir = planStorageDir(plan, defaultStorageDir);
  for (const auto &q : plan) {
    if (q.isCompilerDirective() || q.isDeclaration() || isMemoryStream(q)) continue;
    if (!streamNames.empty() && std::ranges::find(streamNames, q.id) == streamNames.end()) continue;

    std::string path       = (dir / (q.filename.empty() ? q.id : q.filename)).string();
    const std::string type = q.storageType();
    if ((type == "DEFAULT" || type == "DIRECT") && !q.retention.noRetention()) path += "_segment_0";

    const auto check = [&](const std::string &file) -> rdb::Refusal {
      // Walidacja nie tworzy pliku: na nosniku embedded bylby to zapis przy
      // kazdym resecie. Istniejacy plik otwieramy tak jak akcesor, a przy nowym
      // sprawdzamy katalog, w ktorym akcesor dopiero go utworzy.
      const int fd = ::open(file.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
      if (fd >= 0) {
        struct stat info{};
        const int statResult  = ::fstat(fd, &info);
        const int statErr     = errno;
        const int closeResult = ::close(fd);
        const int closeErr    = errno;
        if (statResult != 0)
          return {
              .cls     = rdb::ErrorClass::Environment,
              .message = std::format("cannot inspect output file '{}' for stream '{}': {}", file, q.id, std::strerror(statErr)),
              .err     = statErr};
        if (!S_ISREG(info.st_mode))
          return {.cls     = rdb::ErrorClass::Plan,
                  .message = std::format("output file '{}' for stream '{}' is not a regular file", file, q.id)};
        if (closeResult != 0)
          return {
              .cls     = rdb::ErrorClass::Environment,
              .message = std::format("cannot close output file '{}' for stream '{}': {}", file, q.id, std::strerror(closeErr)),
              .err     = closeErr};
        return {};
      }
      const int openErr = errno;
      if (openErr != ENOENT)
        return {.cls     = openErr == EISDIR || openErr == ENOTDIR ? rdb::ErrorClass::Plan : rdb::ErrorClass::Environment,
                .message = std::format("cannot open output file '{}' for stream '{}': {}", file, q.id, std::strerror(openErr)),
                .err     = openErr};

      const std::filesystem::path parent = std::filesystem::path(file).parent_path().empty()
                                               ? std::filesystem::path(".")
                                               : std::filesystem::path(file).parent_path();
      struct stat parentInfo{};
      if (::stat(parent.c_str(), &parentInfo) != 0) {
        const int err = errno;
        return {.cls     = err == ENOENT || err == ENOTDIR ? rdb::ErrorClass::Plan : rdb::ErrorClass::Environment,
                .message = std::format("cannot open output file '{}' for stream '{}': parent directory '{}' is unavailable: {}",
                                       file, q.id, parent.string(), std::strerror(err)),
                .err     = err};
      }
      if (!S_ISDIR(parentInfo.st_mode))
        return {.cls     = rdb::ErrorClass::Plan,
                .message = std::format("cannot open output file '{}' for stream '{}': parent '{}' is not a directory", file,
                                       q.id, parent.string()),
                .err     = ENOTDIR};
      if (::access(parent.c_str(), W_OK | X_OK) != 0) {
        const int err = errno;
        return {.cls     = rdb::ErrorClass::Environment,
                .message = std::format("cannot create output file '{}' for stream '{}': {}", file, q.id, std::strerror(err)),
                .err     = err};
      }
      return {};
    };

    if (const auto error = check(path); !error.message.empty()) return error;
    if (type == "DEFAULT" || type == "POSIXSHD")
      if (const auto error = check(path + ".shadow"); !error.message.empty()) return error;
  }
  return {};
}

std::string planCounterPath(const qTree &plan) {
  for (const auto &q : plan)
    if (q.id == ":ROTATION" && !q.filename.empty()) return absolutePathOf(q.filename);
  return {};
}
