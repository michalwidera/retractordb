#include "cmdStorage.hpp"

#include <format>
#include <iostream>
#include <print>
#include <utility>

#include "cmdArgs.hpp"
#include "rdb/descriptor.hpp"
#include "rdb/payload.hpp"
#include "rdb/sizeLimits.hpp"
#include "rdb/storage.hpp"

bool ReadCmd::execute(CommandContext &ctx) {
  const auto record = cmdArgs::integer(ctx, reverse_ ? "rread" : "read", "record number");
  if (!record) return false;
  if (*record < 0 || (!ctx.dacc->isDeclared() && std::cmp_greater_equal(*record, ctx.dacc->getRecordsCount())))
    return cmdArgs::refuse(ctx, "record out of range - read command");
  // fire() dopisuje rekord do historii, wiec wolno je wolac tylko po pobraniu nowego (#707).
  const bool fetchNext = ctx.dacc->isDeclared() && reverse_ && *record == 0;
  if (fetchNext) ctx.dacc->bufferState = rdb::sourceState::flux;
  auto returnStatus = reverse_ ? ctx.dacc->revRead(*record) : ctx.dacc->read(*record);
  if (fetchNext && returnStatus) ctx.dacc->fire();
  if (!returnStatus) std::print("{}read: {}\n{}", ctx.colors.RED, returnStatus.error().message(), ctx.colors.RESET);
  // expected == wartosc: falsz takze przy bledzie, wiec blad odczytu daje status `error`.
  ctx.payloadStatus = (returnStatus == rdb::ReadStatus::Ok) ? fetched : error;
  return true;
}

bool ListCmd::execute(CommandContext &ctx) {
  const auto count = cmdArgs::integer(ctx, reverse_ ? "rlist" : "list", "number of records");
  if (!count) return false;
  if (*count < 0) return cmdArgs::refuse(ctx, "record out of range - list command");
  for (std::int64_t i = 0; i < *count; i++) {
    if (std::cmp_greater_equal(i, ctx.dacc->getRecordsCount())) {
      std::print("{}record out of range - list command\n{}", ctx.colors.RED, ctx.colors.RESET);
      break;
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
  const auto record = cmdArgs::integer(ctx, "write", "record number");
  if (!record) return false;
  if (*record < 0 || std::cmp_greater_equal(*record, ctx.dacc->getRecordsCount()))
    return cmdArgs::refuse(ctx, "record out of range - Check append command.");
  // Do 2026-10 warunek brzmial `!writeStatus ? stored : error`, a write() oddawal true przy
  // POWODZENIU - udany zapis konczyl sie statusem `error`, nieudany `stored`.
  auto writeStatus  = ctx.dacc->write(*record);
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
  // Wypisanie bufora po `hex` zostawia std::hex na std::cout, a rozmiary w schemacie sa zawsze dziesietne.
  std::cout << std::dec;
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
  const auto capacity = cmdArgs::integer(ctx, "cap", "capacity");
  if (!capacity) return false;
  if (*capacity < 0 || *capacity > rdb::limits::kMaxHistoryReach)
    return cmdArgs::refuse(ctx, std::format("cap: capacity {} is out of range 0..{}", *capacity, rdb::limits::kMaxHistoryReach));
  ctx.dacc->setCapacity(static_cast<int>(*capacity));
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
