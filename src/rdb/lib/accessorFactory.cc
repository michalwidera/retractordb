#include "rdb/accessorFactory.hpp"

#include <sys/stat.h>

#include <format>

#include <fmt/format.h>

#include "rdb/faccbindev.hpp"
#include "rdb/faccfs.hpp"
#include "rdb/facchost.hpp"
#include "rdb/faccmemory.hpp"
#include "rdb/faccposix.hpp"
#include "rdb/faccposixshd.hpp"
#include "rdb/facctxtsrc.hpp"
#include "rdb/fagrp.hpp"
#include "rdb/storageShadow.hpp"

namespace rdb {

bool isDeclaredType(const std::string_view storageType) {
  return (storageType == "BINFILE") || (storageType == "DEVICE") || (storageType == "TEXTSOURCE") ||
         (RDB_HOST_INPUT && storageType == "HOST");
}

bool isWritableType(const std::string_view storageType) {
  return (storageType == "DEFAULT") || (storageType == "DIRECT") || (storageType == "MEMORY") || (storageType == "POSIX") ||
         (storageType == "POSIXSHD") || (storageType == "GENERIC");
}

namespace {
std::string_view fileKindName(const mode_t mode) {
  if (S_ISREG(mode)) return "a regular file";
  if (S_ISDIR(mode)) return "a directory";
  if (S_ISCHR(mode)) return "a character device";
  if (S_ISBLK(mode)) return "a block device";
  if (S_ISFIFO(mode)) return "a FIFO";
  if (S_ISSOCK(mode)) return "a socket";
  return "an unknown file type";
}
}  // namespace

std::string sourceKindMismatch(const std::string_view storageType, const std::string &path, const mode_t mode) {
  if (storageType == "DEVICE") {
    if (S_ISCHR(mode) || S_ISFIFO(mode)) return {};
    return std::format("DEVICE '{}' is {}, not a character device or FIFO", path, fileKindName(mode));
  }
  if (S_ISREG(mode)) return {};
  const std::string_view keyword = (storageType == "TEXTSOURCE") ? "TEXTFILE" : storageType;
  return std::format("{} '{}' is {}, not a regular file", keyword, path, fileKindName(mode));
}

std::string sourceKindMismatch(const std::string_view storageType, const std::string &path) {
  struct stat sourceStat{};
  if (::stat(path.c_str(), &sourceStat) != 0) return {};
  return sourceKindMismatch(storageType, path, sourceStat.st_mode);
}

Result<std::unique_ptr<FileInterface>> makeAccessor(const std::string_view storageType,  //
                                                    const std::string &storageFile,      //
                                                    Descriptor &descriptor,              //
                                                    const bool oneShot,                  //
                                                    const int percounter,                //
                                                    const bool followFinalLink,          //
                                                    MemoryStore *memory,                 //
                                                    const int archive) {
  if (storageFile.empty()) return fail(Errc::Config, "storage: storage file path is empty - storage not properly configured");
  if (storageType.empty()) return fail(Errc::Config, "storage: storage type is empty - storage type not set");
  if (archive >= 0 && (storageType == "MEMORY" || isDeclaredType(storageType)))
    return fail(Errc::Config, fmt::format("storage: '{}' cannot be opened - a {} stream has no rotation archives",
                                          archiveName(storageFile, archive), storageType));

  if (storageType == "DEFAULT") {
    return std::make_unique<rdb::groupFile<posixBinaryFileWithShadow>>(storageFile, descriptor, descriptor.retention(),
                                                                       percounter, followFinalLink, archive);
  }
  if (storageType == "DIRECT") {
    return std::make_unique<rdb::groupFile<posixBinaryFile>>(storageFile, descriptor, descriptor.retention(), percounter,
                                                             followFinalLink, archive);
  }
  if (storageType == "MEMORY") {
    return std::make_unique<rdb::memoryFile>(storageFile, descriptor, descriptor.storagePolicy(),
                                             memory != nullptr ? *memory : MemoryStore::processDefault());
  }
  // Archiwum GENERIC to ten sam ciag rekordow co POSIX, a posixBinaryFile umie otworzyc je tylko do odczytu.
  if (storageType == "POSIX" || (storageType == "GENERIC" && archive >= 0)) {
    return std::make_unique<rdb::posixBinaryFile>(storageFile, descriptor, percounter, followFinalLink, archive);
  }
  if (storageType == "POSIXSHD") {
    return std::make_unique<rdb::posixBinaryFileWithShadow>(storageFile, descriptor, percounter, followFinalLink, archive);
  }
  if (storageType == "GENERIC") {
    return std::make_unique<rdb::genericBinaryFile>(storageFile, descriptor, percounter, followFinalLink);
  }
  if (storageType == "BINFILE" || storageType == "DEVICE") {
    return std::make_unique<rdb::binaryDeviceRO>(storageFile, descriptor, !oneShot, storageType);
  }
  if (storageType == "TEXTSOURCE") {
    return std::make_unique<rdb::textSourceRO>(storageFile, descriptor, !oneShot);
  }
  if (RDB_HOST_INPUT && storageType == "HOST") return std::make_unique<rdb::hostQueueRO>(storageFile, descriptor);
  // Jedyna sciezka w tej fabryce osiagalna DOWOLNYM poprawnym wywolaniem API: typ magazynu
  // bierze sie z pola TYPE deskryptora albo wprost od wolajacego (argument storage_type
  // wiazania Pythona), wiec literowka w nim trafiala tu prosto w std::exit. Zadna straz w
  // wiazaniu tego nie zatrzymywala - nie zna listy typow, ktora jest wlasnie tutaj.
  return fail(Errc::Config,
              fmt::format("storage: unsupported storage type '{}' - expected one of DEFAULT, DIRECT, MEMORY, POSIX, "
                          "POSIXSHD, GENERIC, DEVICE, TEXTSOURCE",
                          storageType));
}

std::unique_ptr<metaData> makeMetaIndex(const bool declared,               //
                                        const bool hasShadow,              //
                                        const Descriptor &descriptor,      //
                                        const std::string &metaIndexFile,  //
                                        const bool readOnly,               //
                                        const bool inMemory) {
  if (declared) {
    // Źródła deklarowane są tylko do odczytu - wstrzykiwany jest wariant inertny (pusta ścieżka = bez persystencji).
    return std::make_unique<rdb::metaData>(descriptor, "");
  }
  if (inMemory && RDB_MEMORY_INDEX_IN_RAM) return std::make_unique<rdb::metaData>(descriptor, kInMemoryIndex);

  // Posiadanie pliku cienia danych (hasShadow) jest niezależne od posiadania metaindeksu: cień chroni
  // oryginalną zarejestrowaną zawartość danych, metaindeks rejestruje wartości null i przerwy w transmisji.
  // Magazyny z cieniem danych dostają storageShadow (aktualizacje → cień indeksu .meta.shadow); pozostałe -
  // bazowy metaData.
  if (hasShadow) {
    return std::make_unique<rdb::storageShadow>(descriptor, metaIndexFile, readOnly);
  }
  return std::make_unique<rdb::metaData>(descriptor, metaIndexFile, readOnly);
}

}  // namespace rdb
