#include "presenter.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <iostream>  // for operator<<
#include <sstream>
#include <string_view>

#include <boost/lexical_cast.hpp>  // for lexical_cast
#include <boost/regex.hpp>         // IWYU pragma: keep
#include <boost/system/error_code.hpp>

#include "CRSMath.hpp"
#include "executorsmState.hpp"
#include "rdb/error.hpp"

// https://ref.pencilcode.net/turtle/colors.html

using namespace boost;
using namespace CRationalStreamMath;

namespace {
// Identyfikator wezla w DOT. Goly ID dot przyjmuje tylko z [A-Za-z0-9_] i bez cyfry na poczatku;
// nazwa z generatora strumieni (`ch$0`, `STREAM_AGSE_1_3_ch$0`) konczyla sie bledem skladni.
// Nazwy zwykle wychodza bez cudzyslowu, wiec istniejace wzorce pattern-dot.txt sie nie zmieniaja.
std::string dotId(const std::string &id) {
  const bool plain = !id.empty() && std::isdigit(static_cast<unsigned char>(id.front())) == 0 &&
                     std::ranges::all_of(id, [](unsigned char c) { return std::isalnum(c) || c == '_'; });
  return plain ? id : "\"" + id + "\"";
}

// Tekst wstawiany do etykiety wezla shape=record. `| { } < >` sa tam skladnia rekordu, `"` konczy
// napis, a `\` zaczyna sekwencje; nieescapowany literal RQL (`'a|b'`) albo komenda DO SYSTEM z `>`
// dawaly "bad label format" lub blad skladni.
std::string recordLabel(const std::string &text) {
  std::string out;
  for (char c : text) {
    if (std::string_view("\\\"|{}<>").contains(c)) out += '\\';
    out += c;
  }
  return out;
}

// Program jako pola rekordu rozdzielone `|`. Tokeny z argumentem pokazuja go tak jak listing -c
// (CALL(Sqrt), CALL2(to_string[8]), WINDOW_MIN(0)).
void recordProgram(std::ostream &xout, const std::list<token> &program) {
  bool isFirst(true);
  for (auto t : program) {
    if (isFirst)
      isFirst = false;
    else
      xout << "|";
    const std::string sTokenName(t.getStrCommandID());
    if (sTokenName == "PUSH_ID" || sTokenName == "PUSH_VAL" || sTokenName == "PUSH_VAR" || sTokenName == "CALL" ||
        sTokenName == "CALL2" || sTokenName.starts_with("WINDOW_")) {
      std::ostringstream arg;
      arg << t;
      xout << recordLabel(arg.str());
    } else
      xout << recordLabel(sTokenName);
  }
}
}  // namespace

void presenter::graphiz(std::ostream &xout, const boost::program_options::variables_map &vm) {
  //
  // dot call commandline: dot -Tjpg filewithgraph.txt -o file.jpg
  //
  bool bShowFileds      = vm.contains("fields");
  bool bShowStreamProgs = vm.contains("streamprogs");
  bool bShowTags        = vm.contains("tags");
  bool bShowRules       = vm.contains("rules");
  bool bTransparent     = vm.contains("transparent");
  bool bShowRuleProgram = !vm.contains("hideruleprog");

  xout << "digraph structs {" << '\n';
  xout << " node\t[shape=record];" << '\n';
  if (bTransparent) {
    xout << " bgcolor=\"transparent\";" << '\n';
  }
  xout << "";
  std::set<std::string> planStreamRelationsSet;
  for (auto q : coreInstance) {
    if (q.isCompilerDirective()) continue;
    //
    // Stream presentation
    //
    xout << " ";
    xout << dotId(q.id) << "\t";
    xout << "[shape=record,";
    if (q.isDeclaration()) {
      // BINFILE zostaje przy kolorze, ktory przed #346 mialo kazde zrodlo nietekstowe - to byly
      // niemal zawsze pliki binarne. Nowy kolor dostaje DEVICE.
      if (q.kind == sourceKind::binFile)
        xout << "style=filled,fillcolor=Skyblue,color=Black,";
      else if (q.kind == sourceKind::textFile)
        xout << "style=filled,fillcolor=\"#FFF2CC\",color=Black,";
      else if (q.kind == sourceKind::device)
        xout << "style=filled,fillcolor=PaleGreen,color=Black,";
      else
        xout << "style=filled,fillcolor=Red,color=Black,";  // something wrong here - declaration without source kind
    } else if (q.isGenerated())
      xout << "style=filled,fillcolor=Sienna,color=Black,";
    else
      xout << "style=\"filled\",fillcolor=Gray,color=Black,";
    xout << "label=\"";
    xout << q.id;
    xout << "\\ninterval=" << q.rInterval;
    if (q.isDeclaration()) xout << "\\nDeclaration";
    if (q.isGenerated()) xout << ", Auto";
    // Ogon jak w onlyCompileShowProgram(): tylko niezerowy.
    if (q.startupLatency > 0) xout << "\\ntail=" << q.startupLatency;
    if (q.logicalOrigin > 0) xout << "\\norigin=" << q.logicalOrigin;
    // end stream specific
    //
    // fields in stream
    //
    if (bShowFileds) {
      xout << "|";
      xout << "{";
      int dTag(0);
      bool isFirst(true);
      for (const auto &f : q.lSchema) {
        if (isFirst)
          isFirst = false;
        else
          xout << "|";
        if (bShowTags) xout << "<tag" << dTag++ << ">";
        xout << recordLabel(f.field_.rname);
        xout << "(" << GetStringdescFld(f.field_.rtype) << ")";
      }
      xout << "}";
    }  // if ( bShowFileds ) - end of fields in stream
    //
    // stream specific
    //
    xout << "\"]";
    xout << '\n';
    if (!q.isDeclaration()) {
      if (bShowStreamProgs) {
        xout << " " << dotId("prg_" + q.id) << "\t";
        xout << "[shape=box,style=filled,";
        if (q.isReductionRequired()) {
          xout << "fillcolor=Green,color=Black,";
          xout << "label=\"";
        } else if (q.isGenerated()) {
          xout << "fillcolor=Yellow,color=Black,";
          xout << "label=\"";
        } else {
          // These are stream programs
          xout << "fillcolor=Orange,color=Black,";
          xout << "label=\"";
        }
        for (token t : q.lProgram) {
          xout << t.getStrCommandID() << " ";
          if (t.getStrCommandID() != "STREAM_HASH"           //
              && t.getStrCommandID() != "STREAM_ADD"         //
              && t.getStrCommandID() != "STREAM_DEHASH_DIV"  //
              && t.getStrCommandID() != "STREAM_DEHASH_MOD")
            xout << t.getStr_();
          xout << "\\n";
        }
        xout << "\"]";
        xout << '\n';
        //
        // Relation stream plan to stream
        //
        std::string relation(dotId(q.id) + " -> " + dotId("prg_" + q.id));
        planStreamRelationsSet.insert(relation);
      }
      if (bShowRules && !q.lRules.empty()) {
        for (const auto &r : q.lRules) {
          xout << " " << dotId("rule_" + r.name) << "\t";
          xout << "[shape=record,style=filled,";
          xout << "fillcolor=cyan,color=Black,";
          xout << "label=\"";
          xout << "{" << recordLabel(r.name) << "|";

          if (r.action == rule::DUMP) {
            xout << "DO DUMP " << r.dumpRange.first << " TO " << r.dumpRange.second;
            if (r.dump_retention != 0) xout << "\\n RETENTION " << r.dump_retention;
          } else if (r.action == rule::SYSTEM) {
            xout << "DO SYSTEM \\n'" << recordLabel(r.systemCommand) << "'";
          } else if (r.action == rule::SET) {
            xout << "DO SET ?" << recordLabel(coreInstance.variables.at(r.setTarget).name);
          } else {
            xout << "UNKNOWN_ACTION";
          };

          xout << "}";

          if (bShowRuleProgram) {
            xout << "|{";
            recordProgram(xout, r.condition);
            if (r.action == rule::SET) {
              xout << "|";
              recordProgram(xout, r.setValue);
            }
            xout << "}";
          }

          xout << "\"";  // end label
          xout << "]";   // end shape
          xout << '\n';

          std::string relation(dotId(q.id) + " -> " + dotId("rule_" + r.name) + " [color=\"red\" dir=none]");
          planStreamRelationsSet.insert(relation);
        }
      }
    }
  }
  for (const auto &s : planStreamRelationsSet)
    xout << s << '\n';
  //
  // Due this variable we eleminate redundant relation on schema
  //
  std::set<std::string> streamRelationsSet;
  //
  // Programs that show build of data stream
  //
  if (bShowTags) {
    for (const auto &q : coreInstance) {
      int dTag(0);
      for (const auto &f : q.lSchema) {
        if (q.isDeclaration()) continue;
        xout << " ";
        xout << dotId(q.id + "_tag" + std::to_string(dTag)) << "\t";
        if (q.isDeclaration())
          xout << "[shape=record,style=filled,fillcolor=Sienna,color=Black,"
                  "label=\"";
        else
          xout << "[shape=record,label=\"";
        xout << recordLabel(f.field_.rname);
        xout << "|";
        xout << "{";
        if (q.isDeclaration())
          xout << "Declaration";
        else
          recordProgram(xout, f.lProgram);
        xout << "}";
        xout << "\"";
        xout << "]";
        xout << '\n';
        // Relation1
        std::string relation(dotId(q.id) + ":" + "tag" + lexical_cast<std::string>(dTag) + " -> " +
                             dotId(q.id + "_tag" + lexical_cast<std::string>(dTag)) + " [style=dotted]");
        streamRelationsSet.insert(relation);
        // Pole z agregatem okna wskazuje wezel swojej grupy; kilka pol moze czytac jedna grupe.
        for (auto t : f.lProgram)
          if (t.getStrCommandID().starts_with("WINDOW_"))
            streamRelationsSet.insert(dotId(q.id + "_tag" + std::to_string(dTag)) + " -> " +
                                      dotId(q.id + "_window" + std::to_string(std::get<int>(t.getVT()))) + " [style=dotted]");
        ++dTag;
      }
      // Tabela grup okna jak w onlyCompileShowProgram(): zrodlo, szerokosc i program wartosci rekordu.
      for (size_t windowIndex = 0; windowIndex < q.windowGroups.size(); ++windowIndex) {
        const auto &group = q.windowGroups[windowIndex];
        xout << " " << dotId(q.id + "_window" + std::to_string(windowIndex)) << "\t";
        xout << "[shape=record,label=\"";
        std::string header("WINDOW " + std::to_string(windowIndex) + ": " + group.source);
        if (group.program.empty()) header += "[" + std::to_string(group.slot) + "]";
        header += " rows=" + std::to_string(group.width);
        xout << recordLabel(header);
        if (!group.program.empty()) {
          xout << "|{";
          recordProgram(xout, group.program);
          xout << "}";
        }
        xout << "\"]" << '\n';
      }
    }
  }
  //
  // Stream realtions
  //
  for (const auto &q : coreInstance) {
    for (auto t : q.lProgram) {
      if (t.getStrCommandID() == "PUSH_STREAM") {
        if (q.isDeclaration()) continue;
        std::string relation(dotId((bShowStreamProgs ? "prg_" : "") + q.id) + " -> " + dotId(t.getStr_()));
        streamRelationsSet.insert(relation);
      }
    }
  }
  for (const auto &s : streamRelationsSet)
    xout << s << '\n';
  xout << "}" << '\n';
}  // presenter::graphiz

void presenter::qFieldsProgram() {
  std::cout << '\n';
  std::cout << "fcnt_ref\tid_ref\ttoken\tvalue" << '\n';
  for (const auto &q : coreInstance) {
    for (const auto &f : q.lSchema) {
      for (auto t : f.lProgram) {
        std::cout << q.id << "\t";
        std::cout << f.field_.rname << "\t";

        if (t.getStrCommandID() == "PUSH_ID")
          std::cout << t;
        else
          std::cout << t.getStrCommandID();

        std::cout << '\n';
      }
    }
  }
}

void presenter::qFields() {
  std::cout << '\n';
  std::cout << "fcnt\tid_ref\tfName" << '\n';
  for (const auto &q : coreInstance) {
    int loccnt(0);
    for (const auto &f : q.lSchema) {
      std::cout << ++loccnt << "\t";
      std::cout << q.id << "\t";
      std::cout << f.field_.rname << "\t";
      std::cout << '\n';
    }
  }
}

void presenter::qPrograms() {
  std::cout << '\n';
  std::cout << "qcnt\tid_ref\ttoken\tvalue" << '\n';
  for (const auto &q : coreInstance) {
    int loccnt(0);
    for (auto t : q.lProgram) {
      std::cout << ++loccnt << "\t";
      std::cout << q.id << "\t";
      std::cout << t.getStrCommandID() << "\t";
      std::cout << t.getStr_();
      std::cout << '\n';
    }
  }
}

void presenter::qRules() {
  std::cout << '\n';
  std::cout << "qcnt\tid\tid_ref\taction" << '\n';
  for (const auto &q : coreInstance) {
    int loccnt(0);
    for (const auto &r : q.lRules) {
      std::cout << ++loccnt << "\t";
      std::cout << q.id << "\t";
      std::cout << r.name << "\t";
      if (r.action == rule::DUMP) {
        std::cout << "DUMP " << r.dumpRange.first << " TO " << r.dumpRange.second;
        if (r.dump_retention != 0) std::cout << " RETENTION " << r.dump_retention;
      } else if (r.action == rule::SYSTEM) {
        std::cout << "SYSTEM '" << r.systemCommand << "'";
      } else if (r.action == rule::SET) {
        std::cout << "SET ?" << coreInstance.variables.at(r.setTarget).name;
      } else {
        std::cout << "UNKNOWN_ACTION";
      }
      std::cout << '\n';
    }
  }
}

void presenter::qSet() {
  std::cout << '\n';
  std::cout << "id\tlen prg\tlen sch\tinterval\tfilename" << '\n';
  for (const auto &q : coreInstance) {
    std::cout << q.id << "\t";
    std::cout << (int)q.lProgram.size() << "\t";
    std::cout << (int)q.lSchema.size() << "\t";
    std::cout << q.rInterval << "\t";
    std::cout << q.filename << "\t";
    std::cout << '\n';
  }
}

void presenter::onlyCompileShowProgram() {
  for (const auto &q : coreInstance) {
    std::cout << q.id;
    if (!q.isCompilerDirective()) std::cout << "(" << q.rInterval << ")";
    // Ogon zapytania: ile początkowych slotów nie ma jeszcze zdefiniowanego wyniku. Raportowany
    // tylko gdy niezerowy, żeby listing planów bez opóźnienia pozostał niezmieniony.
    if (q.startupLatency > 0) std::cout << "\ttail=" << q.startupLatency;
    // Origin: indeks pierwszego istniejącego rekordu. Ta sama zasada raportowania co dla ogona -
    // tylko gdy niezerowy, żeby plany bez okien wyglądały jak dotąd.
    if (q.logicalOrigin > 0) std::cout << "\torigin=" << q.logicalOrigin;
    if (!q.filename.empty()) std::cout << "\t" << q.filename;
    // Tylko jawna klauzula TIMEOUT (#347), jak ogon: listing planow bez niej zostaje bez zmian.
    // Wymierna, w tej samej postaci co interwal. Wartosc z retractor.toml nie jest czescia planu,
    // wiec jej tu nie ma.
    if (q.timeoutSeconds) std::cout << "\ttimeout=" << *q.timeoutSeconds;
    std::cout << '\n';
    for (auto t : q.lProgram)
      if (t.getStrCommandID() == "PUSH_ID" ||          //
          t.getStrCommandID() == "PUSH_STREAM" ||      //
          t.getStrCommandID() == "PUSH_VAL" ||         //
          t.getStrCommandID() == "STREAM_SUBTRACT" ||  //
          t.getStrCommandID() == "STREAM_AGSE" ||      //
          t.getStrCommandID() == "STREAM_TIMEMOVE")
        std::cout << "\t:- " << t << '\n';
      else
        std::cout << "\t:- " << t.getStrCommandID() << '\n';

    for (const auto &f : q.lSchema) {
      std::cout << "\t";
      std::cout << f.field_.rname << ": " << GetStringdescFld(f.field_.rtype);
      if (f.field_.rarray > 1) std::cout << '[' << f.field_.rarray << ']';
      std::cout << '\n';
      // Agregat okna rekordowego niesie numer swojej grupy (query::windowGroups), a kilka
      // agregatow o jednym ksztalcie dzieli jedna grupe - bez tej liczby nie widac w planie,
      // ktore pola czytaja to samo okno.
      for (auto tf : f.lProgram)
        if ((tf.getStrCommandID() == "PUSH_ID") || (tf.getStrCommandID() == "CALL") || (tf.getStrCommandID() == "CALL2") ||
            (tf.getStrCommandID() == "PUSH_VAL") || (tf.getStrCommandID() == "PUSH_VAR") ||
            tf.getStrCommandID().starts_with("WINDOW_"))
          std::cout << "\t\t" << tf << '\n';
        else
          std::cout << "\t\t" << tf.getStrCommandID() << '\n';
    }

    // Tabela grup okna. Bez niej `WINDOW_MIN(0)` nie mowi, PO CZYM idzie okno - a od
    // 2026-08-31 argumentem moze byc cale wyrazenie, ktore w programie pola juz nie stoi:
    // resolveWindowAggregates() przenosi je tutaj. Wypisujemy wylacznie zapytania, ktore okna
    // maja, wiec zrzut planu bez okien jest bajtowo taki sam jak przedtem.
    for (size_t windowIndex = 0; windowIndex < q.windowGroups.size(); ++windowIndex) {
      const auto &group = q.windowGroups[windowIndex];
      std::cout << "\tWINDOW " << windowIndex << ": " << group.source;
      if (group.program.empty()) std::cout << '[' << group.slot << ']';
      std::cout << " rows=" << group.width << '\n';
      for (auto tw : group.program) {
        if ((tw.getStrCommandID() == "PUSH_ID") || (tw.getStrCommandID() == "CALL") || (tw.getStrCommandID() == "CALL2") ||
            (tw.getStrCommandID() == "PUSH_VAL"))
          std::cout << "\t\t" << tw << '\n';
        else
          std::cout << "\t\t" << tw.getStrCommandID() << '\n';
      }
    }

    for (const auto &r : q.lRules) {
      std::cout << "\tRULE " << r.name << '\n';

      const auto printProgram = [](const std::list<token> &program) {
        for (auto tf1 : program) {
          if ((tf1.getStrCommandID() == "PUSH_ID") || (tf1.getStrCommandID() == "CALL") || (tf1.getStrCommandID() == "CALL2") ||
              (tf1.getStrCommandID() == "PUSH_VAL") || (tf1.getStrCommandID() == "PUSH_VAR"))
            std::cout << "\t\t" << tf1 << '\n';
          else
            std::cout << "\t\t" << tf1.getStrCommandID() << '\n';
        }
      };
      printProgram(r.condition);

      switch (r.action) {
        case rule::DUMP:
          std::cout << "\t\t" << "DO DUMP " << r.dumpRange.first << " TO " << r.dumpRange.second;
          if (r.dump_retention != 0) std::cout << " RETENTION " << r.dump_retention;
          break;
        case rule::SYSTEM:
          std::cout << "\t\t" << "DO SYSTEM '" << r.systemCommand << "'";
          break;
        case rule::SET:
          // Program prawej strony pod naglowkiem akcji - w tej samej postaci co warunek.
          std::cout << "\t\t" << "DO SET ?" << coreInstance.variables.at(r.setTarget).name << " =" << '\n';
          printProgram(r.setValue);
          continue;
        default:
          std::cout << "\t\t" << "UNKNOWN_ACTION";
          rdb::fatal("presenter::onlyCompileShowProgram: unknown rule action");
      }

      std::cout << '\n';
    }
  }
}

rdb::Result<> presenter::sequenceDiagram(int gridType, int cycleCount) {
  const int msInSec = 1000;
  bool isGridOn     = (gridType != 0);

  std::cout << "% Creating diagram output grid is " << (isGridOn ? "on" : "off") << ", cycle count:" << cycleCount << '\n';
  // https://swirly.dev

  // Pusty plan sprawdzany przed rachunkiem siatki: wartownicy INT_MAX/INT_MIN w rational<int>
  // przepelnialy `minInterval * msInSec` (UB), a wynik konczyl sie sukcesem bez diagramu.
  RDB_TRY_ASSIGN(const auto intervals, coreInstance.getAvailableTimeIntervals());
  if (intervals.empty()) return rdb::fail(rdb::Errc::Config, "presenter: plan holds no streams - nothing to draw");

  auto minInterval = boost::rational<int>(std::numeric_limits<int>::max());
  auto maxInterval = boost::rational<int>(std::numeric_limits<int>::min());
  for (const auto &q : coreInstance) {
    if (q.isCompilerDirective()) continue;
    if (q.rInterval < minInterval) minInterval = q.rInterval;
    if (q.rInterval > maxInterval) maxInterval = q.rInterval;
  }
  std::cout << "% Minimum interval is " << boost::rational_cast<int>(minInterval * msInSec) << "ms" << '\n';
  std::cout << "% Maximum interval is " << boost::rational_cast<int>(maxInterval * msInSec) << "ms" << '\n';

  auto divider = boost::rational_cast<int>(maxInterval / minInterval);
  if (divider > 2) divider--;

  auto grid = boost::rational_cast<int>(minInterval * msInSec / divider);
  std::cout << "% Grid time is " << grid << "ms, divider:" << divider << '\n';

  auto cycleStepInt = boost::rational_cast<int>((maxInterval * msInSec) / grid);
  std::cout << "% Full cycle step count in grid is " << cycleStepInt << '\n';

  if (cycleStepInt <= 0) return rdb::fail(rdb::Errc::Config, "presenter: cycle step is zero or negative");
  if (cycleCount > std::numeric_limits<int>::max() / cycleStepInt)
    return rdb::fail(rdb::Errc::Config, "presenter: cycle count is too large");
  TimeLine tl(intervals);

  /// @requirements-exempt proc_t: Zbior procesow i interwal uzywane do prezentacji diagramu.
  struct proc_t {
    std::set<std::string> procSet;
    int interval;
  };

  std::vector<proc_t> proc;
  boost::rational<std::int64_t> prev_interval(0);

  int stepCounter = 0;
  int stepLimit   = cycleCount * cycleStepInt;
  while (true) {
    std::set<std::string> procSetVar;
    for (const auto &it : coreInstance)
      if (tl.isThisDeltaAwaitCurrentTimeSlot(it.rInterval)) procSetVar.insert(it.id);

    RDB_TRY_ASSIGN(const auto slot, tl.getNextTimeSlot());
    boost::rational<std::int64_t> interval(slot * msInSec);
    int period(boost::rational_cast<int>(interval - prev_interval));
    prev_interval = interval;

    proc.push_back(proc_t{.procSet = procSetVar, .interval = period});
    stepCounter++;
    if (stepCounter >= stepLimit) break;
    int emptyCount = period / grid;

    for (int j = 0; j < emptyCount - 1; j++) {
      proc.push_back(proc_t{.procSet = std::set<std::string>{}, .interval = grid});
      stepCounter++;
      if (stepCounter >= stepLimit) break;
    }
    if (stepCounter >= stepLimit) break;
  }

  char objChar         = 'a';
  const char stateChar = '-';
  const char gridChar  = '|';

  for (const auto &q : coreInstance) {
    int gridCount = 0;
    if (q.isCompilerDirective()) continue;
    if (!q.isDeclaration()) continue;
    std::cout << stateChar;
    if (isGridOn) std::cout << gridChar;
    for (const auto &p : proc) {
      if (p.procSet.contains(q.id))
        std::cout << objChar;
      else
        std::cout << stateChar;
      gridCount++;
      if (isGridOn && (gridCount % cycleStepInt == 0)) std::cout << gridChar;
    }
    std::cout << stateChar;
    std::cout << '\n';
    if (q.rInterval.denominator() == 1)
      std::cout << "title = " << q.id << "," << q.rInterval.numerator() << '\n';
    else
      std::cout << "title = " << q.id << "," << q.rInterval << '\n';
    objChar++;
    std::cout << '\n';
  }

  for (auto q : coreInstance) {
    int gridCount = 0;
    if (q.isCompilerDirective()) continue;
    if (q.isDeclaration()) continue;

    auto it =
        std::ranges::find_if(processedLines, [&q](const std::pair<std::string, std::string> &p) { return p.first == q.id; });
    if (it != processedLines.end()) {
      std::cout << "> " << it->second << '\n';
      std::cout << '\n';
    }
    std::cout << stateChar;
    if (isGridOn) std::cout << gridChar;
    for (const auto &p : proc) {
      if (p.procSet.contains(q.id))
        std::cout << objChar;
      else
        std::cout << stateChar;
      gridCount++;
      if (isGridOn && (gridCount % cycleStepInt == 0)) std::cout << gridChar;
    }
    std::cout << stateChar;
    std::cout << '\n';
    if (q.rInterval.denominator() == 1)
      std::cout << "title = " << q.id << "," << q.rInterval.numerator() << '\n';
    else
      std::cout << "title = " << q.id << "," << q.rInterval << '\n';
    objChar++;
    std::cout << '\n';
  }
  return {};
}

int presenter::run(const boost::program_options::variables_map &vm) {
  try {
    if (vm.contains("tags") && !vm.contains("fields")) {
      std::cerr << "Conflicting parameters." << '\n';
      std::cerr << "Tags are referencing fields - when you set tags, leave field in dots" << '\n';
      return system::errc::invalid_argument;
    }
    if (vm.contains("dot")) {
      graphiz(std::cout, vm);
    } else if (vm.contains("csv")) {
      qSet();
      qPrograms();
      qFields();
      qFieldsProgram();
      qRules();
    } else if (vm.contains("diagram")) {
      std::string sDiagramArgument = vm["diagram"].as<std::string>();

      std::string::size_type const secondArgLocation(sDiagramArgument.find_last_of(':'));
      std::string gridArg = sDiagramArgument.substr(0, secondArgLocation);
      // Caly tekst musi byc liczba: atoi przyjmowal literowke jako 0 (`--diagram x` rysowal bez siatki).
      auto parseInt = [](std::string_view text, int &value) {
        const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
        return ec == std::errc{} && end == text.data() + text.size();
      };
      int cycleCount{1};
      if (secondArgLocation != std::string::npos &&
          (!parseInt(std::string_view(sDiagramArgument).substr(secondArgLocation + 1), cycleCount) || cycleCount < 1)) {
        std::cerr << "Diagram cycle count is invalid." << '\n';
        return system::errc::invalid_argument;
      }

      if (gridArg.empty()) {
        std::cerr << "Diagram grid type not specified." << '\n';
        return system::errc::invalid_argument;
      }
      int gridType{0};
      if (!parseInt(gridArg, gridType) || gridType < 0 || gridType > 1) {
        std::cerr << "Diagram grid type is invalid." << '\n';
        return system::errc::invalid_argument;
      }
      if (auto drawn = sequenceDiagram(gridType, cycleCount); !drawn) {
        std::cerr << "\nFATAL: " << drawn.error().message() << '\n';
        return system::errc::operation_not_permitted;  // EPERM == 1 == EXIT_FAILURE
      }
    } else {
      onlyCompileShowProgram();
    }
  } catch (std::exception &e) {
    // Bledy SILNIKA tu nie przychodza - rdzen zwraca je wartoscia (rdb/error.hpp). Blad osi
    // czasu wraca z sequenceDiagram i wychodzi wyzej jako "FATAL: ..." z kodem EPERM == 1, tak
    // jak do 2026-10 robil to catch(const rdb::Error&). Bez SPDLOG: presenter nie wciaga spdloga;
    // to sciezka narzedziowa (-c, --dot), uruchamiana z terminala, gdzie stderr JEST kanalem
    // diagnostycznym. Ten catch zostaje dla bibliotek zewnetrznych (boost::regex, iostream).
    std::cerr << e.what() << '\n';
    return system::errc::interrupted;
  }
  return system::errc::success;
}
