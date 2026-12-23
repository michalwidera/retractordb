#include "cmdStorage.hpp"

#include <iostream>
#include <print>

#include "rdb/descriptor.hpp"
#include "rdb/payload.hpp"
#include "rdb/storage.hpp"

bool ReadCmd::execute(CommandContext &ctx) {
  int record;
  std::cin >> record;
  if (!ctx.dacc->isDeclared() && record >= ctx.dacc->getRecordsCount()) {
    std::print("{}record out of range - read command\n{}", ctx.colors.RED, ctx.colors.RESET);
    return false;
  }
  if (ctx.dacc->isDeclared()) ctx.dacc->bufferState = rdb::sourceState::flux;
  auto returnStatus = reverse_ ? ctx.dacc->revRead(record) : ctx.dacc->read(record);
  if (ctx.dacc->isDeclared()) ctx.dacc->fire();
  if (!returnStatus) std::print("{}read: {}\n{}", ctx.colors.RED, returnStatus.error().message(), ctx.colors.RESET);
  // expected == wartosc: falsz takze przy bledzie, wiec blad odczytu daje status `error`.
  ctx.payloadStatus = (returnStatus == rdb::ReadStatus::Ok) ? fetched : error;
  return true;
}

bool ListCmd::execute(CommandContext &ctx) {
  int record{0};
  std::cin >> record;
  for (int i = 0; i < record; i++) {
    if (static_cast<size_t>(i) >= ctx.dacc->getRecordsCount()) {
      std::print("{}record out of range - list command\n{}", ctx.colors.RED, ctx.colors.RESET);
      continue;
    }
    auto returnStatus = reverse_ ? ctx.dacc->revRead(i) : ctx.dacc->read(i);
    ctx.payloadStatus = (returnStatus == rdb::ReadStatus::Ok) ? fetched : error;
    if (ctx.payloadStatus == error) {
      if (returnStatus)
        std::print("{}fetch error\n{}", ctx.colors.RED, ctx.colors.RESET);
      else
        std::print("{}fetch error: {}\n{}", ctx.colors.RED, returnStatus.error().message(), ctx.colors.RESET);
      continue;
    }
    std::cout << ctx.colors.ORANGE << rdb::singleLineFormat << *(ctx.dacc->getPayload()) << ctx.colors.RESET << "\n";
  }
  return false;
}

std::pair<std::string, std::vector<std::string>> WriteCmd::usage() const {
  return {"write [n]", {"from payload send record to database"}};
}

bool WriteCmd::execute(CommandContext &ctx) {
  size_t record{0};
  std::cin >> record;
  if (record >= ctx.dacc->getRecordsCount()) {
    std::print("{}record out of range - Check append command.\n{}", ctx.colors.RED, ctx.colors.RESET);
    return false;
  }
  // Do 2026-10 warunek brzmial `!writeStatus ? stored : error`, a write() oddawal true przy
  // POWODZENIU - udany zapis konczyl sie statusem `error`, nieudany `stored`.
  auto writeStatus  = ctx.dacc->write(record);
  ctx.payloadStatus = (writeStatus && *writeStatus == rdb::WriteStatus::Ok) ? stored : error;
  if (!writeStatus) std::print("{}write: {}\n{}", ctx.colors.RED, writeStatus.error().message(), ctx.colors.RESET);
  return true;
}

std::pair<std::string, std::vector<std::string>> DumpCmd::usage() const { return {"dump", {"show payload memory"}}; }

bool DumpCmd::execute(CommandContext &ctx) {
  auto payloadSpan = ctx.dacc->getPayload()->span();
  for (auto byte : payloadSpan) {
    std::print("{:02x} ", static_cast<unsigned>(byte));
  }
  std::print("\n");
  return true;
}

std::pair<std::string, std::vector<std::string>> AppendCmd::usage() const { return {"append", {"append payload to database"}}; }

bool AppendCmd::execute(CommandContext &ctx) {
  if (auto written = ctx.dacc->write(); (!written || *written != rdb::WriteStatus::Ok)) {
    std::print("{}append: {}\n{}", ctx.colors.RED, written ? "read-only storage" : written.error().message(), ctx.colors.RESET);
    ctx.payloadStatus = error;
    return true;
  }
  ctx.payloadStatus = stored;
  return true;
}

std::pair<std::string, std::vector<std::string>> PurgeCmd::usage() const {
  return {"purge", {"remove all records from database"}};
}

bool PurgeCmd::execute(CommandContext &ctx) {
  if (auto purged = ctx.dacc->purge(); !purged)
    std::print("{}purge: {}\n{}", ctx.colors.RED, purged.error().message(), ctx.colors.RESET);
  return true;
}

std::pair<std::string, std::vector<std::string>> SizeCmd::usage() const { return {"size", {"show database size in records"}}; }

bool SizeCmd::execute(CommandContext &ctx) {
  std::println("{} Record(s)", ctx.dacc->getRecordsCount());
  std::println("{} Byte(s) per record.", ctx.dacc->descriptor.getSizeInBytes());
  return false;
}

bool DescCmd::execute(CommandContext &ctx) {
  if (compact_)
    std::cout << ctx.colors.YELLOW << rdb::singleLineFormat << ctx.dacc->descriptor << ctx.colors.RESET << "\n";
  else
    std::cout << ctx.colors.YELLOW << ctx.dacc->descriptor << ctx.colors.RESET << "\n";
  return false;
}

std::pair<std::string, std::vector<std::string>> CapCmd::usage() const {
  return {"cap [value]", {"set device stream backread capacity"}};
}

bool CapCmd::execute(CommandContext &ctx) {
  int backCapacityValue{};
  std::cin >> backCapacityValue;
  ctx.dacc->setCapacity(backCapacityValue);
  return true;
}

std::pair<std::string, std::vector<std::string>> RoxCmd::usage() const {
  return {"rox", {"remove on exit flip (data, .desc, .meta)"}};
}

bool RoxCmd::execute(CommandContext &ctx) {
  if (ctx.dacc->isArchive()) {
    std::print("{}rox: a rotation archive is read-only\n{}", ctx.colors.RED, ctx.colors.RESET);
    return false;
  }
  ctx.rox = !ctx.rox;
  ctx.dacc->setDisposable(ctx.rox);
  return true;
}
