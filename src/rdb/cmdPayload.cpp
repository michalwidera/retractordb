#include "cmdPayload.hpp"

#include <algorithm>
#include <format>
#include <iostream>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "cmdArgs.hpp"
#include "rdb/descriptor.hpp"
#include "rdb/payload.hpp"

namespace {

/// Wartosci jednego pola; pozycja wskazuje jego pierwszy element w rekordzie splaszczonym.
struct Assignment {
  int position;
  std::vector<rdb::descFldVT> values;
};

/// `earlier` to pola podane juz w tym samym poleceniu: drugi raz tego samego pola podac nie wolno (#744).
std::optional<Assignment> assignmentArgument(const CommandContext &ctx, const std::string_view command,
                                             const std::string &fieldName, const std::span<const Assignment> earlier = {}) {
  const auto &descriptor = ctx.dacc->descriptor;
  for (int position = 0; position < descriptor.flatElementCount(); ++position) {
    const auto place = descriptor.flatIndexToDescriptorPosition(position);
    if (!place || descriptor[place->first].rname != fieldName) continue;
    if (std::ranges::contains(earlier, position, &Assignment::position)) {
      cmdArgs::refuse(ctx, std::format("{}: field '{}' given twice", command, fieldName));
      return std::nullopt;
    }
    const auto &field = descriptor[place->first];
    Assignment assignment{.position = position, .values = {}};
    for (int element = 0; element < rdb::flatElementCount(field); ++element) {
      auto value = cmdArgs::fieldValue(ctx, command, field.rtype);
      if (!value) return std::nullopt;
      assignment.values.push_back(std::move(*value));
    }
    return assignment;
  }
  cmdArgs::refuse(ctx, std::format("{}: unknown field '{}'", command, fieldName));
  return std::nullopt;
}

/// Zmiana bufora - wolana dopiero, gdy wszystkie argumenty polecenia sa poprawne.
void store(CommandContext &ctx, const Assignment &assignment) {
  int position = assignment.position;
  for (const auto &value : assignment.values)
    ctx.dacc->getPayload()->setItemVT(position++, value);
  ctx.payloadStatus = changed;
}

}  // namespace

std::pair<std::string, std::vector<std::string>> SetCmd::usage() const {
  return {"set [field][value]", {"set payload field value"}};
}

bool SetCmd::execute(CommandContext &ctx) {
  const auto fieldName = cmdArgs::nextWord();
  if (!fieldName) return cmdArgs::refuse(ctx, "set: missing field name");
  if (const auto assignment = assignmentArgument(ctx, "set", *fieldName)) store(ctx, *assignment);
  return false;
}

bool PrintCmd::execute(CommandContext &ctx) {
  if (tabular_)
    std::cout << ctx.colors.ORANGE << rdb::singleLineFormat << *(ctx.dacc->getPayload()) << ctx.colors.RESET << "\n";
  else
    std::cout << ctx.colors.ORANGE << *(ctx.dacc->getPayload()) << ctx.colors.RESET;
  return false;
}

std::pair<std::string, std::vector<std::string>> InputCmd::usage() const {
  return {"input [[field][value]]", {"fill payload, all fields; pairs may continue on next lines"}};
}

bool InputCmd::execute(CommandContext &ctx) {
  // Tyle par, ile pol danych, a kazda dla innego pola - czyli komplet, bez wartosci z poprzedniego rekordu.
  std::vector<Assignment> record;
  for (auto missing = ctx.dacc->descriptor.dataFields().size(); missing > 0; --missing) {
    // Kolejne pary moga stac w kolejnych liniach, wiec tylko nazwa pola przechodzi przez koniec linii.
    std::string fieldName;
    if (!(std::cin >> fieldName)) return cmdArgs::refuse(ctx, "input: missing field name");
    auto assignment = assignmentArgument(ctx, "input", fieldName, record);
    if (!assignment) return false;
    record.push_back(std::move(*assignment));
  }
  for (const auto &assignment : record)
    store(ctx, assignment);
  return false;
}

bool HexCmd::execute(CommandContext &ctx) {
  ctx.dacc->getPayload()->setHex(hex_);
  return true;
}
