#pragma once
#include "ICommand.hpp"

/// Pozycja w poleceniach setpos i getpos powinna:
/// - [xtrdb.position.flat~1] być numerem elementu rekordu spłaszczonego, liczonym od 0 bez pól konfiguracyjnych schematu; element tablicy ma własny numer, a STRING jeden.
class SetPosCmd : public ICommand {
 private:
  [[nodiscard]] std::pair<std::string, std::vector<std::string>> usage() const override;
  bool execute(CommandContext &ctx) override;
};

class GetPosCmd : public ICommand {
 private:
  [[nodiscard]] std::pair<std::string, std::vector<std::string>> usage() const override;
  bool execute(CommandContext &ctx) override;
};
