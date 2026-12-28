#include "cmdOpen.hpp"

#include <format>
#include <iostream>
#include <print>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "cmdArgs.hpp"
#include "rdb/descriptor.hpp"
#include "rdb/error.hpp"
#include "rdb/storageRotation.hpp"

std::pair<std::string, std::vector<std::string>> OpenCmd::usage() const {
  return {"open file [schema]",
          {"open or create database with schema", "example: open test_db { INTEGER value STRING name[3] }"}};
}

bool OpenCmd::execute(CommandContext &ctx) {
  auto fileName = cmdArgs::nextWord();
  if (!fileName || fileName->contains('{')) {
    // Jak przy kazdej odmowie open: dalsze polecenia skryptu nie moga trafic do poprzednio otwartego magazynu.
    ctx.dacc.reset();
    return cmdArgs::refuse(ctx, std::format("unrecognized or missing file:{}", fileName.value_or("")));
  }
  ctx.file            = std::move(*fileName);
  const auto archived = rdb::parseArchiveName(ctx.file);
  auto created =
      archived ? rdb::storage::openArchive(archived->file, archived->file, archived->number, ctx.storageParam, ctx.storagePolicy)
               : rdb::storage::create(ctx.file, ctx.file, ctx.storageParam, ctx.storagePolicy);
  if (!created) {
    std::print("{}open: {}\n{}", ctx.colors.RED, created.error().message(), ctx.colors.RESET);
    ctx.dacc.reset();
    return false;
  }
  ctx.dacc = std::move(*created);
  rdb::Result<> opened;
  ctx.dacc->allowRefDirs(ctx.refDirs);

  // Archiwum bez .desc odrzuca attachDescriptor(): schemat z klamer musialby zapisac nowy plik.
  if (archived || ctx.dacc->descriptorFileExist()) {
    // attachDescriptor() nie konczy procesu i nie rzuca: odmowe (brak albo uszkodzenie .desc,
    // nieudane otwarcie magazynu) zwraca bledem. xtrdb jest powloka interaktywna: odmowa ma
    // zostac zgloszona i zostawic operatora przy prompcie, a nie wyrzucic go z narzedzia.
    opened = ctx.dacc->attachDescriptor();
  } else {
    // Bez `.desc` schemat jest obowiazkowy i stoi w klamrach. Pierwszy znak sprawdzamy podgladem, bez
    // konsumowania, wiec nastepne polecenie skryptu zostaje poleceniem. Do 2026-09-27 petla brala
    // tokeny az do `}` bez kontroli strumienia: polecenia szly do schematu, a na koncu wejscia `>>`
    // nie zmienialo `token` i ostatni token doklejal sie bez konca (#334, 8 GB w 2 min).
    std::cin >> std::ws;
    if (std::cin.peek() != '{') {
      std::print("{}open: no descriptor file for '{}' and no schema - use: open {} {{ <schema> }}\n{}", ctx.colors.RED, ctx.file,
                 ctx.file, ctx.colors.RESET);
      ctx.dacc.reset();
      return false;
    }
    std::string schema;
    std::string token;
    while (!token.contains('}')) {
      if (!(std::cin >> token)) {
        std::print("{}open: schema for '{}' is not closed with '}}'\n{}", ctx.colors.RED, ctx.file, ctx.colors.RESET);
        ctx.dacc.reset();
        return false;
      }
      schema += token;
      schema += ' ';
    }
    std::stringstream schemaStream(schema);
    rdb::Descriptor desc;
    schemaStream >> desc;
    // Schemat przychodzi wprost od operatora, wiec literowka jest tu przypadkiem
    // NORMALNYM, a nie awaryjnym. Do fazy 1 konczyla xtrdb przez exit(EPERM) w listenerze
    // parsera; teraz ekstraktor zapala failbit i komenda odmawia, zostawiajac powloke.
    if (schemaStream.fail()) {
      std::print("{}invalid schema:{}\n{}", ctx.colors.RED, schema, ctx.colors.RESET);
      // Magazyn powstal przed odczytem schematu i zostalby bez deskryptora - kazda
      // nastepna komenda widzialaby otwarta baze, ktorej nie da sie uzyc.
      ctx.dacc.reset();
      return false;
    }
    opened = ctx.dacc->attachDescriptor(&desc);
  }
  if (!opened) {
    std::print("{}open: {}\n{}", ctx.colors.RED, opened.error().message(), ctx.colors.RESET);
    ctx.dacc.reset();
    return false;
  }
  if (const std::string warning = ctx.dacc->indexWarning(); !warning.empty()) std::println(std::cerr, "warning: {}", warning);
  ctx.payloadStatus = clean;
  ctx.rox           = false;
  ctx.dacc->setDisposable(false);
  if (ctx.dacc->isDeclared()) ctx.dacc->setCapacity(1);
  return true;
}
