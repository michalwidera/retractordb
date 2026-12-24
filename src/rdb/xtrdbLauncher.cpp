#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/spdlog.h>
#include <boost/program_options.hpp>

#include "appConfig.hpp"
#include "bus.hpp"
#include "cmdArgs.hpp"
#include "cmdDropFile.hpp"
#include "cmdFieldAccess.hpp"
#include "cmdMeta.hpp"
#include "cmdOpen.hpp"
#include "cmdPayload.hpp"
#include "cmdStatus.hpp"
#include "cmdStorage.hpp"
#include "config.h"
#include "constants.hpp"
#include "ICommand.hpp"
#include "rdb/storage.hpp"
#include "serviceLockDir.hpp"
#include "uxSysTermTools.hpp"
#include "xtrdbStorageMap.hpp"
#include "xtrdbTypes.hpp"

namespace {
constexpr int kHelpColumnWidth = 32;
}

// Błędy wiersza poleceń (po::error) łapie blok przy parsowaniu opcji; do #621 wychodziły z main
// i kończyły proces przez terminate. Pozostała ścieżka wyjątku to std::format_error z std::print
// w nagłówkach systemowych <print>/<format>; łańcuchy formatujące są stałymi compile-time i nie rzucają.
// NOLINTNEXTLINE(bugprone-exception-escape)
int main(int argc, char *argv[]) {
  const auto filelog = setupLoggerMain(std::string(argv[0]), false);

  namespace po = boost::program_options;
  po::options_description desc("Allowed options");
  std::string mapDatafile;
  // clang-format off
  desc.add_options()
      ("help,h",       "produce help message")
      ("storagemap,s", po::value<std::string>(&mapDatafile), "show storage structure for specified file")
      ("noprompt,n",   "suppress prompt and ok output");
  // clang-format on

  // Legacy: bare "noprompt" positional arg (used in test scripts as: xtrdb noprompt < script)
  bool cliNoPrompt = false;
  std::vector<char *> filteredArgs{argv[0]};
  for (int i = 1; i < argc; ++i) {
    if (std::string_view(argv[i]) == "noprompt")
      cliNoPrompt = true;
    else
      filteredArgs.push_back(argv[i]);
  }

  po::variables_map vm;
  try {
    po::store(po::command_line_parser(static_cast<int>(filteredArgs.size()), filteredArgs.data()).options(desc).run(), vm);
    po::notify(vm);
  } catch (const po::error &e) {
    // Ten sam kod co xretractor i xqry przy blednej opcji (EINTR).
    std::println(std::cerr, "{}: {}", argv[0], e.what());
    spdlog::shutdown();
    return static_cast<int>(std::errc::interrupted);
  }

  if (vm.contains("noprompt")) cliNoPrompt = true;

  if (vm.contains("help")) {
    std::print("{} - data accessing tool.\n\nUsage: {} [option]\n\n", argv[0], argv[0]);
    std::cout << desc;  // boost::program_options::options_description - brak std::formatter
    std::print("{}\nLog: {}\n{}\n", config_line, filelog, warranty);
    spdlog::shutdown();
    return 0;
  }

  if (vm.contains("storagemap")) {
    showStorageMap(mapDatafile);
    spdlog::shutdown();
    return 0;
  }

  payloadStatusType payloadStatus{clean};

  Colors colors{
      .GREEN  = "\x1B[32m",
      .RED    = "\x1B[31m",
      .ORANGE = "\x1B[33m",
      .BLUE   = "\x1B[34m",
      .YELLOW = "\x1B[93m",
      .RESET  = "\033[0m",
      .BLINK  = "\x1b[5m",
  };

  std::string storagePolicy = "DEFAULT";

  if (cliNoPrompt) colors = {};

  AppConfig appCfg;
  try {
    appCfg = loadAppConfig();
  } catch (const std::exception &e) {
    SPDLOG_ERROR("{}", e.what());
    std::println(std::cerr, "ERROR: {}", e.what());
    spdlog::shutdown();
    return 1;
  }
  if (!appCfg.storageRefDirsError.empty()) {
    std::println(std::cerr, "Configuration error: {}", appCfg.storageRefDirsError);
    spdlog::shutdown();
    return 1;
  }

  {
    // Kazda instancja - bezimienna, nazwana, w przestrzeni RDB_NAMESPACE - trzyma przez caly czas
    // pracy wlasny plik z jednej rodziny w katalogu blokad, wiec przegladamy cala rodzine, a katalog
    // bierzemy z tej samej konfiguracji (paths.lock_dir) co silnik.
    const std::filesystem::path lockDir = ipc::serviceLockDir(appCfg.lockDir);
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(lockDir, ec)) {
      const std::string name = entry.path().filename().string();
      if (!ipc::serviceLockInstance(name)) continue;
      // Katalog jest zapisywalny dla wszystkich: O_NONBLOCK, bo podlozone FIFO zawieszalo xtrdb na
      // open, i O_NOFOLLOW. Silnik trzyma blokade w zwyklym pliku, wiec dowiazanie, FIFO i znikniety
      // wpis to nie silnik. Kazda inna porazka znaczy "nie da sie sprawdzic" - nie "silnika brak".
      const int fd = open(entry.path().c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
      if (fd == -1) {
        if (errno == ENOENT || errno == ELOOP) continue;
        std::println(std::cerr, "cannot verify whether xretractor is running (lock {}: {}) - refusing to use xtrdb.",
                     entry.path().string(), std::strerror(errno));
        spdlog::shutdown();
        return 1;
      }
      struct stat info{};
      if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
        close(fd);
        continue;
      }
      const bool running = (flock(fd, LOCK_SH | LOCK_NB) == -1 && (errno == EWOULDBLOCK || errno == EAGAIN));
      close(fd);
      if (running) {
        std::println(std::cerr, "xretractor is running (lock {}) - stop it before using xtrdb.", entry.path().string());
        spdlog::shutdown();
        return 1;
      }
    }
    // Drugi dowod zycia (#573): plik blokady w /tmp kasuje czyszczenie wedlug wieku, a PrivateTmp
    // chowa go przed xtrdb, wiec bez niego zywy silnik wygladalby na zatrzymany. Slot na magistrali
    // wlasnej przestrzeni RDB_NAMESPACE od pliku nie zalezy. Segmentu brak albo nie da sie go
    // podlaczyc - wtedy decyduje sam plik, bo silnik startuje w tym stanie bez magistrali.
    const std::string segment = bus::segmentName();
    const bus::Bus reader(segment, false);
    if (const auto live = reader.instances(); !live.empty()) {
      const auto &owner = live.front();
      std::println(std::cerr, "xretractor is running (pid {}, instance '{}', bus {}) - stop it before using xtrdb.", owner.pid,
                   owner.name, segment);
      spdlog::shutdown();
      return 1;
    }
  }

  std::unique_ptr<rdb::storage> dacc;
  std::string file;
  std::string storageParam;
  bool rox                = false;
  std::string_view prompt = cliNoPrompt ? "" : ".";
  std::string_view ok     = cliNoPrompt ? "" : "ok\n";

  CommandContext ctx{.dacc          = dacc,
                     .payloadStatus = payloadStatus,
                     .file          = file,
                     .storageParam  = storageParam,
                     .storagePolicy = storagePolicy,
                     .colors        = colors,
                     .rox           = rox,
                     .refDirs       = appCfg.storageRefDirs};

  std::map<std::string, std::unique_ptr<ICommand>> commands;
  commands["append"]   = std::make_unique<AppendCmd>();
  commands["cap"]      = std::make_unique<CapCmd>();
  commands["dec"]      = std::make_unique<HexCmd>(false);
  commands["desc"]     = std::make_unique<DescCmd>(false);
  commands["descc"]    = std::make_unique<DescCmd>(true);
  commands["dropfile"] = std::make_unique<DropFileCmd>();
  commands["dump"]     = std::make_unique<DumpCmd>();
  commands["getpos"]   = std::make_unique<GetPosCmd>();
  commands["hex"]      = std::make_unique<HexCmd>(true);
  commands["input"]    = std::make_unique<InputCmd>();
  commands["list"]     = std::make_unique<ListCmd>(false);
  commands["meta"]     = std::make_unique<MetaCmd>();
  commands["metaraw"]  = std::make_unique<MetaRawCmd>();
  commands["open"]     = std::make_unique<OpenCmd>();
  commands["print"]    = std::make_unique<PrintCmd>(false);
  commands["printt"]   = std::make_unique<PrintCmd>(true);
  commands["purge"]    = std::make_unique<PurgeCmd>();
  commands["read"]     = std::make_unique<ReadCmd>(false);
  commands["rlist"]    = std::make_unique<ListCmd>(true);
  commands["rox"]      = std::make_unique<RoxCmd>();
  commands["rread"]    = std::make_unique<ReadCmd>(true);
  commands["set"]      = std::make_unique<SetCmd>();
  commands["setpos"]   = std::make_unique<SetPosCmd>();
  commands["size"]     = std::make_unique<SizeCmd>();
  commands["status"]   = std::make_unique<StatusCmd>();
  commands["write"]    = std::make_unique<WriteCmd>();

  std::string cmd;
  while (true) {
    if (cmd != "#") std::cout << prompt;  // std::cout (powiązany z std::cin) gwarantuje flush przed odczytem - std::print nie
    // Koniec wejscia konczy sesje jak `quit`. Nieudane `>>` nie zmienia `cmd`, wiec do 2026-09-27
    // skrypt bez `quit` powtarzal ostatnie polecenie w nieskonczonosc.
    if (!(std::cin >> cmd)) break;
    if (cmd == "exit" || cmd == "quit" || cmd == "q") break;
    if (cmd == "#" || cmd == "rem") {
      // Two comment styles: # suppresses output entirely (used in test scripts),
      // rem behaves like a normal command (prints ok). Both consume the rest of the line.
      std::string rest;
      std::getline(std::cin, rest);
      if (cmd == "rem") std::print("{}", ok);
      continue;
    }
    if (cmd == "quitdrop" || cmd == "qd") {
      if (dacc && dacc->isArchive())
        std::print("{}{}: a rotation archive is read-only, nothing removed\n{}", colors.RED, cmd, colors.RESET);
      else if (dacc)
        dacc->setDisposable(true);
      break;
    }
    if (cmd == "echo") {
      std::string rest;
      std::getline(std::cin, rest);
      std::print("{}{}\n{}", colors.BLINK, rest, colors.RESET);
      continue;
    }
    if (cmd == "storage") {
      if (const auto path = cmdArgs::nextWord())
        storageParam = *path;
      else
        cmdArgs::refuse(ctx, "storage: missing path");
      continue;
    }
    if (cmd == "policy") {
      if (const auto name = cmdArgs::nextWord()) {
        storagePolicy = *name;
        std::ranges::transform(storagePolicy, storagePolicy.begin(), ::toupper);
      } else {
        cmdArgs::refuse(ctx, "policy: missing name");
      }
      continue;
    }

    if (auto it = commands.find(cmd); it != commands.end()) {
      if (it->second->requiresConnection() && !dacc) {
        std::print("{}unconnected\n{}", colors.RED, colors.RESET);
        continue;
      }
      // Warstwa magazynu zglasza bledy wartoscia (rdb::Result) i kazda komenda wypisuje swoj
      // blad sama, zostawiajac operatora przy prompcie. Do 2026-10 stal tu catch(rdb::Error),
      // bo magazyn rzucal. Straz przy dacc powyzej zostaje: cmdOpen zeruje magazyn, ktorego nie
      // udalo mu sie otworzyc, wiec kolejne komendy odbijaja sie o "unconnected" zamiast siegac
      // po nullptr. Zlamany niezmiennik silnika (RDB_ASSERT) konczy proces - to blad w kodzie,
      // nie w komendzie.
      if (!it->second->execute(ctx)) continue;
    } else if (cmd == "help" || cmd == "h") {
      std::print("{}", colors.GREEN);
      for (auto [c, d] : std::initializer_list<std::pair<std::string_view, std::string_view>>{
               {"exit|quit|q", "exit"},
               {"quitdrop|qd", "exit & drop artifacts (data, .desc, .meta)"},
               {"storage [path]", "set storage path for database"},
               {"policy [name]", "set storage policy"},
               {"echo", "print message on terminal"},
               {"system", "execute system command"},
               {"#|rem [text]", "comment line"},
               {"help|h", "show this help"},
           })
        std::print("{:<{}}{}\n", c, kHelpColumnWidth, d);
      for (auto &[name, cmdPtr] : commands) {
        auto [cmd, desc] = cmdPtr->usage();
        if (cmd.empty()) continue;
        std::print("{:<{}}", cmd, kHelpColumnWidth);
        if (!desc.empty()) std::print("{}", desc[0]);
        std::print("\n");
        for (size_t i = 1; i < desc.size(); ++i)
          std::print("{}{}\n", std::string(kHelpColumnWidth, ' '), desc[i]);
      }
      std::print("{} - data accessing tool.\n\n{}\nLog: {}\n{}\n{}", argv[0], config_line, filelog, warranty, colors.RESET);
    } else if (!dacc) {
      std::print("{}unconnected\n{}", colors.RED, colors.RESET);
      continue;
    } else if (cmd == "system") {
      std::string systemCommand;
      std::getline(std::cin, systemCommand);
      if (const int rc = std::system(systemCommand.c_str()); rc != 0)
        std::print("{}system command error: {}\n{}", colors.RED, rc, colors.RESET);
    } else {
      std::print("{}?\n{}", colors.RED, colors.RESET);
      continue;
    }
    std::print("{}", ok);
  }
  dacc.reset();
  spdlog::shutdown();
  return 0;
}
