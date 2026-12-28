#pragma once
#include "ICommand.hpp"

/// Obiekt klasy DropFileCmd powinien:
/// - [xtrdb.dropfile.closed-list~1] usuwać pliki dopiero po odczytaniu całej listy zakończonej słowem `}` w tej samej linii, a bez niego nie usuwać żadnego.
/// - [xtrdb.dropfile.remove-error~1] zgłaszać komunikatem każdy plik, którego nie udało się usunąć, usuwać pozostałe i pomijać milczeniem pliki nieistniejące.
class DropFileCmd : public ICommand {
 private:
  [[nodiscard]] std::pair<std::string, std::vector<std::string>> usage() const override;
  [[nodiscard]] bool requiresConnection() const override { return false; }
  bool execute(CommandContext &ctx) override;
};
