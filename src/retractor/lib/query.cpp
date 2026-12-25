#include "query.hpp"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <utility>

#include <fmt/format.h>
#include <spdlog/spdlog.h>

#include "qTree.hpp"
#include "rdb/error.hpp"

// Remis interwalu rozstrzyga nazwa, bo kolejnosc wezlow planu jest nosna, a rowne interwaly sa regula:
// przed resolveStreamIntervals() kazdy SELECT ma interwal 0. Kolejnosc wezlow to kolejnosc przetwarzania
// w takcie; zasiewa tez przeglad w qTree::topologicalSort(), a przez niego numeracje pol rozwijanych
// z `*` i wybor substratu, ktory zostaje po deduplikacji. Porzadek po samym interwale zostawial ja
// algorytmowi sortowania, innemu w libstdc++ i w libc++, wiec ten sam plan ukladal sie inaczej na
// Linuksie i na macOS (#280; zmierzone 2026-12-24: 21 z 255 planow repozytorium, wszystkie od 17 wezlow).
// Nazwy porownuja sie bajt po bajcie, bez ustawien regionalnych.
bool operator<(const query &lhs, const query &rhs) {
  if (lhs.rInterval != rhs.rInterval) return lhs.rInterval < rhs.rInterval;
  return lhs.id < rhs.id;
}

deviceTimeout effectiveDeviceTimeout(const query &qry, const std::optional<double> configured, const bool noClock) {
  if (noClock) return {.seconds = 0.0, .origin = "no-clock"};
  if (qry.timeoutSeconds) return {.seconds = boost::rational_cast<double>(*qry.timeoutSeconds), .origin = "RQL"};
  if (configured) return {.seconds = *configured, .origin = "config"};
  return {.seconds = 0.0, .origin = "default"};
}

void query::reset() {
  id.clear();
  filename.clear();
  rInterval = 0;
  lSchema.clear();
  lProgram.clear();
  isDisposable     = false;
  isOneShot        = false;
  isLoop           = false;
  isHold           = false;
  isSubstrat       = false;
  kind             = sourceKind::none;
  isDeprecatedFile = false;
  declarationLine  = 0;
  deprecatedNotations.clear();
  generatorSize = notAGenerator;
  policy        = std::make_pair("DEFAULT", 0);
  retention     = rdb::retention_t{.segments = 0, .capacity = 0};
  timeoutSeconds.reset();
}

/** Construktor set */

query::query(boost::rational<int> rInterval, std::string id) : rInterval(rInterval), id(std::move(id)) {}

query::query() = default;

int query::getFieldIndex(const field &f_arg) {
  int idx(0);
  for (const auto &f : lSchema) {
    if (f.field_.rname == f_arg.field_.rname)  // Todo
      return idx;
    ++idx;
  }
  // Pole pochodzi ze schematu tego samego zapytania - brak znaczy blad w kodzie wolajacego.
  rdb::fatal(fmt::format("query::getFieldIndex: field '{}' not found in query '{}'", f_arg.field_.rname, id));
}

/// Czy klauzula FROM ma wiecej niz jeden operator, czyli wymaga wydzielenia substratow.
///
/// Wykonanie przyjmuje program klauzuli FROM o DOKLADNIE jednym operatorze - patrz GetArgs(),
/// ktore odrzuca program dluzszy niz trzy tokeny, i dataModel::constructInputPayload().
/// Kompilator sprowadza do tej postaci extractIntermediateStreams(), a ta funkcja decyduje,
/// kiedy go uruchomic.
///
/// Reduktory (`.avg`/`.min`/`.max`/`.sumc` oraz rownowazne AVG()/MIN()/MAX()/SUMC()) sa na
/// tej liscie od 2026-08-29. Bez nich program `[PUSH_STREAM, STREAM_AGSE, STREAM_SUM]` mial
/// licznik 1 i nie trafial do wydzielenia, a GetArgs() czytal go jako dwa argumenty
/// i operator - bral STREAM_AGSE za nazwe strumienia. Postac dwuoperatorowa byla wczesniej
/// nieosiagalna sposobem innym niz `(a.sumc)>2`, ktore konczylo sie
/// `FATAL: unexpected program size in computeRequiredCapacities`.
bool query::isReductionRequired() {
  const auto isStreamOperator = [](const token &t) {
    switch (t.getCommandID()) {
      case STREAM_HASH:
      case STREAM_DEHASH_DIV:
      case STREAM_DEHASH_MOD:
      case STREAM_ADD:
      case STREAM_SUBTRACT:
      case STREAM_TIMEMOVE:
      case STREAM_AGSE:
      case STREAM_AVG:
      case STREAM_MIN:
      case STREAM_MAX:
      case STREAM_SUM:
        return true;
      default:
        return false;
    }
  };
  return std::ranges::count_if(lProgram, isStreamOperator) > 1;
}

bool query::is(command_id command) {
  return std::ranges::any_of(lProgram, [command](const auto &t) { return t.getCommandID() == command; });
}

std::vector<std::string> query::getDepStream() {
  std::vector<std::string> lRetVal;
  for (auto &t : lProgram)
    if (t.getCommandID() == PUSH_STREAM) lRetVal.push_back(std::get<std::string>(t.getVT()));
  return lRetVal;
}

// Typ niesie polityka tylko wtedy, gdy go wybiera: MEMORY (VOLATILE, STORAGE MEMORY) albo profil
// dyrektywy :SUBSTRAT. Polityka "DEFAULT" typu nie wybiera i nie moze przykryc STORAGE z planu -
// do 2026-09-27 TYPE DEFAULT z niej zamienial `STORAGE DIRECT` w magazyn DEFAULT z .shadow (D7).
std::string query::storageType() const {
  return (policy.second != 0 && policy.first != "DEFAULT") ? policy.first : storage_policy;
}

rdb::Descriptor query::descriptorStorage() {
  rdb::Descriptor retVal{};
  for (auto &f : lSchema)
    retVal += rdb::Descriptor(f.field_.rname,   //
                              f.field_.rlen,    //
                              f.field_.rarray,  //
                              f.field_.rtype);

  if (!isDeclaration()) {
    if (!retention.noRetention()) {
      retVal += rdb::Descriptor("", static_cast<int>(retention.segments), static_cast<int>(retention.capacity), rdb::RETENTION);
    }
    if (policy.second != 0) {
      retVal += rdb::Descriptor("", static_cast<int>(policy.second), 0, rdb::RETMEMORY);
      retVal += rdb::Descriptor(storageType(), 0, 0, rdb::TYPE);
    }
    return retVal;
  }
  retVal += rdb::Descriptor(filename, 0, 0, rdb::REF);

  // TYPE wynika z rodzaju ze slowa kluczowego (#346). Heurystyka `.txt` zyje juz tylko
  // w tlumaczeniu przestarzalego `FILE` w parserze. TEXTFILE zachowuje dawna nazwe typu
  // magazynu TEXTSOURCE, wiec jego `.desc` sprzed zmiany nadal pasuje.
  switch (kind) {
    case sourceKind::binFile:
      retVal += rdb::Descriptor("BINFILE", 0, 0, rdb::TYPE);
      break;
    case sourceKind::textFile:
      retVal += rdb::Descriptor("TEXTSOURCE", 0, 0, rdb::TYPE);
      break;
    case sourceKind::device:
      retVal += rdb::Descriptor("DEVICE", 0, 0, rdb::TYPE);
      break;
    case sourceKind::host:
      retVal += rdb::Descriptor("HOST", 0, 0, rdb::TYPE);
      break;
    case sourceKind::none:
      rdb::fatal(fmt::format("query::descriptorStorage: declaration '{}' has no source kind", id));
  }

  return retVal;
}

void query::fillDescriptor(const std::list<field> &lSchemaVar, rdb::Descriptor &val, const std::string &id) {
  auto i{0};
  for (const auto &f : lSchemaVar) {
    if (f.field_.rlen == 0) continue;
    val += rdb::Descriptor(id + "_" + std::to_string(i++),  //
                           f.field_.rlen,                   //
                           f.field_.rarray,                 //
                           f.field_.rtype);
  };
}

rdb::Descriptor query::descriptorFrom(qTree &coreInstance) {
  rdb::Descriptor retVal{};
  if (isDeclaration()) {
    retVal += descriptorStorage();
    return retVal;
  }

  auto [arg1, arg2, cmd]{GetArgs(lProgram)};
  switch (cmd.getCommandID()) {
    case STREAM_AVG:
    case STREAM_MAX:
    case STREAM_MIN:
    case STREAM_SUM: {
      auto [sourceType, sourceLen] = coreInstance.getQuery(arg1).descriptorStorage().widestFieldType();
      auto [maxType, maxLen]       = reductionResultField(sourceType, sourceLen);
      retVal += rdb::Descriptor(id + "_0", maxLen, 1, maxType);
    } break;
    case STREAM_HASH: {
      retVal.composeHashDescriptorFrom(id, coreInstance.getQuery(arg1).descriptorStorage(),
                                       coreInstance.getQuery(arg2).descriptorStorage());
      retVal.removeConfigurationFields();
    } break;
    case STREAM_DEHASH_DIV:
    case STREAM_DEHASH_MOD:
    case STREAM_SUBTRACT:
    case STREAM_TIMEMOVE: {
      fillDescriptor(coreInstance.getQuery(arg1).lSchema, retVal, id);
    } break;
    case PUSH_STREAM: {
      fillDescriptor(coreInstance.getQuery(cmd.getStr_()).lSchema, retVal, id);
    } break;
    case STREAM_ADD: {
      fillDescriptor(coreInstance.getQuery(arg1).lSchema, retVal, id);
      fillDescriptor(coreInstance.getQuery(arg2).lSchema, retVal, id);
    } break;
    case STREAM_AGSE: {
      // * INFO - sync with dataModel.cpp

      // 	:- PUSH_STREAM core -> delta_source (arg[0]) - operation
      //  :- STREAM_AGSE 2,3 -> window_length, window_step (arg[1])

      auto [step, length] = std::get<std::pair<int, int>>(cmd.getVT());
      // Krok niedodatni odrzuca kompilator jako pierwszy swoj przebieg po rozwinieciu generatorow
      // (compiler::checkStreamReferences), zanim cokolwiek zbuduje stad deskryptor - wiec tutaj
      // jest to juz niezmiennik, a nie literowka w zapytaniu.
      RDB_ASSERT(step > 0, "query::descriptorFrom: AGSE step must be > 0, got {}", step);
      auto [maxType, maxLen] = coreInstance.getQuery(arg1).descriptorStorage().widestFieldType();
      for (int i = 0; i < abs(length); i++) {
        retVal += rdb::Descriptor{rdb::flatSlotField(id + "_" + std::to_string(i), maxType, maxLen)};
      }
    } break;
    default:
      rdb::fatal(fmt::format("query::descriptorFrom: undefined cmd {} str:{}", cmd.getStrCommandID(), cmd.getStr_()));
  }

  if (!retention.noRetention()) {
    retVal += rdb::Descriptor("", static_cast<int>(retention.segments), static_cast<int>(retention.capacity), rdb::RETENTION);
  }
  return retVal;
}

std::tuple<std::string, std::string, token> GetArgs(std::list<token> &prog) {
  auto eIt = prog.begin();
  std::string sArg1;
  std::string sArg2;
  // Program klauzuli FROM po wydzieleniu substratow ma 1..3 tokeny; wolaja to wylacznie przebiegi
  // kompilatora po extractIntermediateStreams() i kod wykonania planu skompilowanego.
  RDB_ASSERT(prog.size() < 4, "query::GetArgs: program too large - {} tokens, expected at most 3", prog.size());
  if (prog.size() == 1) sArg1 = (*eIt).getStr_();   // 1
  if (prog.size() > 1) sArg1 = (*eIt++).getStr_();  // 2,3
  if (prog.size() > 2) sArg2 = (*eIt++).getStr_();  // 3

  token cmd(*eIt);
  return std::make_tuple(sArg1, sArg2, cmd);
}

std::ostream &operator<<(std::ostream &os, const query &s) {
  os << "QRY/";
  os << "id:" << s.id << ",";
  os << "filename:" << s.filename << ",";
  os << "rInterval:" << s.rInterval << ",";
  os << "lSchema:";
  for (const auto &i : s.lSchema)
    os << i << ",";
  os << "lProgram:";
  for (const auto &i : s.lProgram)
    os << i << ",";
  return os;
}
