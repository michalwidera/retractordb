#include "cmdDropFile.hpp"

#include <filesystem>
#include <format>
#include <print>
#include <system_error>
#include <utility>

#include "cmdArgs.hpp"

namespace {

// Nazwa wzgledna oznacza plik w magazynie. Katalog magazynu na jej poczatku rozpoznajemy po skladowych sciezki.
// Do 0.1.18 wystarczylo, ze wystapil gdziekolwiek w napisie: po `storage db` polecenie `dropfile inputdb }`
// kasowalo ./inputdb zamiast db/inputdb (#741).
std::filesystem::path inStorage(const std::filesystem::path &storageDir, const std::filesystem::path &name) {
  const auto inside   = name.lexically_normal().lexically_relative(storageDir.lexically_normal());
  const bool prefixed = name.is_relative() && !inside.empty() && inside != "." && *inside.begin() != "..";
  return storageDir / (prefixed ? inside : name);  // nazwa bezwzgledna zastepuje tu katalog magazynu
}

}  // namespace

std::pair<std::string, std::vector<std::string>> DropFileCmd::usage() const {
  return {"dropfile [file1] [file2] ... }", {"remove listed file(s), end with } on the same line"}};
}

bool DropFileCmd::execute(CommandContext &ctx) {
  // Najpierw cala lista, potem kasowanie. Do 0.1.16 kazde slowo szlo do remove() od razu i az do slowa z `}`,
  // wiec bez klamry kasowane byly takze pliki nazwane w nastepnych poleceniach skryptu (#707).
  std::vector<std::string> names;
  auto word = cmdArgs::nextWord();
  if (word == "{") word = cmdArgs::nextWord();
  for (; word && *word != "}"; word = cmdArgs::nextWord())
    names.push_back(std::move(*word));
  if (!word) return cmdArgs::refuse(ctx, "dropfile: the list has to end with '}' on the same line - nothing removed");

  bool removed = true;
  for (auto &object : names) {
    if (!ctx.storageParam.empty()) object = inStorage(ctx.storageParam, object).string();
    std::error_code error;
    std::filesystem::remove(object, error);  // brak pliku nie jest bledem - skrypty sprzataja w ciemno
    if (!error) continue;
    std::print("{}dropfile: cannot remove '{}': {}\n{}", ctx.colors.RED, object, error.message(), ctx.colors.RESET);
    removed = false;
  }
  return removed;
}
