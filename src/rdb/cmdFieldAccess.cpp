#include "cmdFieldAccess.hpp"

#include <any>
#include <format>
#include <iostream>
#include <optional>
#include <print>
#include <string_view>
#include <utility>

#include <boost/rational.hpp>

#include "cmdArgs.hpp"
#include "rdb/descriptor.hpp"
#include "rdb/payload.hpp"
#include "rdb/rationalFormat.hpp"

namespace {

/// Element rekordu splaszczonego wskazany argumentem: jego pozycja i pole, do ktorego nalezy.
struct Element {
  int position;
  const rdb::rField &field;
};

std::optional<Element> elementArgument(const CommandContext &ctx, const std::string_view command) {
  const auto position = cmdArgs::integer(ctx, command, "position");
  if (!position) return std::nullopt;
  const auto &descriptor = ctx.dacc->descriptor;
  if (std::in_range<int>(*position)) {
    const int flat = static_cast<int>(*position);
    if (const auto place = descriptor.flatIndexToDescriptorPosition(flat))
      return Element{.position = flat, .field = descriptor[place->first]};
  }
  cmdArgs::refuse(ctx, std::format("{}: position {} is out of range - the record has {} element(s), counted from 0", command,
                                   *position, descriptor.flatElementCount()));
  return std::nullopt;
}

}  // namespace

std::pair<std::string, std::vector<std::string>> SetPosCmd::usage() const {
  return {"setpos [position][value]", {"set payload value, array elements have own positions"}};
}

bool SetPosCmd::execute(CommandContext &ctx) {
  const auto element = elementArgument(ctx, "setpos");
  if (!element) return false;
  auto value = cmdArgs::fieldValue(ctx, "setpos", element->field.rtype);
  if (!value) return false;
  ctx.dacc->getPayload()->setItemVT(element->position, std::move(value));
  ctx.payloadStatus = changed;
  return false;
}

std::pair<std::string, std::vector<std::string>> GetPosCmd::usage() const {
  return {"getpos [position]", {"show payload value, array elements have own positions"}};
}

bool GetPosCmd::execute(CommandContext &ctx) {
  const auto element = elementArgument(ctx, "getpos");
  if (!element) return false;
  const auto valueOpt = ctx.dacc->getPayload()->getItem(element->position);
  if (!valueOpt.has_value()) {
    std::print("{}: null\n", element->field.rname);
    return false;
  }
  const std::any &value = *valueOpt;
  if (value.type() == typeid(std::monostate))
    std::print("null\n");
  else if (value.type() == typeid(std::string))
    std::print("{}\n", std::any_cast<std::string>(value));
  else if (value.type() == typeid(int))
    std::print("{}\n", std::any_cast<int>(value));
  else if (value.type() == typeid(unsigned))
    std::print("{}\n", std::any_cast<unsigned>(value));
  else if (value.type() == typeid(uint8_t))
    std::print("{}\n", static_cast<unsigned int>(std::any_cast<uint8_t>(value)));
  else if (value.type() == typeid(boost::rational<int>))
    std::print("{}\n", std::any_cast<boost::rational<int>>(value));
  else if (value.type() == typeid(float))
    std::cout << std::any_cast<float>(value)
              << "\n";  // std::cout: domyślny format (6 cyfr znaczących) - std::print dałby inny zapis
  else if (value.type() == typeid(double))
    std::cout << std::any_cast<double>(value) << "\n";  // jw. - zachowanie zgodne z dotychczasowym wyjściem
  return true;
}
