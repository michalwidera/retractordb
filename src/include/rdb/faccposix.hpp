#pragma once

#include <memory>
#include <vector>

#include "descriptor.hpp"
#include "fainterface.hpp"
#include "storageRotation.hpp"

namespace rdb {

/// @brief Implementacja binarnego magazynu rekordów opartego na deskryptorze pliku POSIX.
///
/// Obiekt klasy posixBinaryFile powinien:
/// - [faccposix.posix-binary-file.1~1] implementować interfejs FileInterface dla binarnego pliku rekordowego,
/// - [faccposix.posix-binary-file.2~1] umożliwiać dopisywanie rekordów oraz zapis i odczyt rekordu od wskazanej pozycji w pliku,
/// - [faccposix.posix-binary-file.3~1] traktować Descriptor jako źródło rozmiaru pojedynczego rekordu,
/// - [faccposix.posix-binary-file.4~1] ignorować parametr nullBitset przy zapisie i czyścić go przy odczycie; klasa nie przechowuje metadanych null,
/// - [faccposix.posix-binary-file.5~1] zwracać przez count() liczbę rekordów wynikającą z rozmiaru pliku danych,
/// - [faccposix.posix-binary-file.6~1] obsługiwać purge przez write(nullptr, ..., 0), opróżniając plik danych w miejscu (deskryptor pozostaje ważny),
/// - [faccposix.posix-binary-file.7~2] przez discard() zamykać deskryptor bez fsync, usuwać plik i rezygnować z rotacji - dla właściciela, który porzuca plik celowo,
/// - [faccposix.posix-binary-file.8~1] przy tworzeniu obiektu odtwarzać spójny stan istniejącego pliku przez przycięcie niepełnego końca do wielokrotności rozmiaru rekordu,
/// - [faccposix.posix-binary-file.9~1] przy niszczeniu obiektu zamykać deskryptor pliku i podejmować próbę utrwalenia danych przez fsync,
/// - [faccposix.posix-binary-file.10~2] jeśli parametr percounter jest nieujemny, próbować po zamknięciu przemianować plik do postaci `<nazwa>.old<percounter>`, a gdy ta nazwa jest zajęta - zostawić oba pliki bez zmian,
/// - [faccposix.posix-binary-file.11~1] po nieudanym dopisaniu przywracać długość pliku sprzed zapisu i zwracać kod błędu zapisu; udany zapis nie wykonuje w tym celu żadnych wywołań systemowych,
/// - [faccposix.posix-binary-file.12~1] gdy urwanego końca pliku nie da się usunąć (po nieudanym dopisaniu albo przy tworzeniu obiektu), odrzucać dopisania i nadpisania z EIO aż do udanego purge; odczyt działa dalej,
/// - [faccposix.posix-binary-file.13~1] dla numeru archiwum innego niż kLiveFile otwierać plik `<nazwa>.old<archive>` wyłącznie do odczytu: nie tworzyć go, nie przycinać ani nie rotować, brak pliku zgłaszać przez initializationError(), a każdy zapis i purge odrzucać z EROFS.
///
/// @note Klasa nie zapewnia dodatkowej warstwy trwałości ani wersjonowania poza bezpośrednim zapisem do jednego pliku binarnego.

class posixBinaryFile : public FileInterface {
  std::string filename_;
  const ssize_t recordSize_;
  /**
   * @brief Posix File Descriptor
   */
  int fd{-1};
  int percounter_;
  int archive_;
  std::string initializationError_;
  int initializationErrno_{0};
  bool writeBlocked_{false};  ///< w pliku zostal urwany rekord, ktorego nie dalo sie usunac

  ssize_t undoAppend(off_t length, ssize_t error);

 public:
  /// @param followFinalLink plik danych spod REF wolajacego moze byc dowiazaniem (#374, storageFile.hpp)
  /// @param archive numer archiwum rotacji do odczytu; fileName podaje wtedy nazwe sprzed rotacji
  posixBinaryFile(std::string_view fileName, const Descriptor &descriptor, int percounter = -1, bool followFinalLink = false,
                  int archive = kLiveFile);
  ~posixBinaryFile() override;

  // Kopia zamknelaby ten sam deskryptor dwa razy; akcesor zyje wylacznie w unique_ptr (R-01, #274).
  posixBinaryFile(const posixBinaryFile &)            = delete;
  posixBinaryFile &operator=(const posixBinaryFile &) = delete;

  using FileInterface::read;
  using FileInterface::write;
  ssize_t write(const uint8_t *ptrData, const std::vector<bool> &nullBitset, size_t position) override;
  ssize_t read(uint8_t *ptrData, std::vector<bool> &nullBitset, size_t position) override;

  auto name() -> std::string & override;
  [[nodiscard]] Result<size_t> count() override;
  [[nodiscard]] const std::string &initializationError() const override { return initializationError_; }
  [[nodiscard]] int initializationErrno() const override { return initializationErrno_; }

  /// @brief Zamyka i usuwa plik bez fsync, wylacza rotacje w destruktorze (groupFile: retencja i purge).
  ///        Obiekt nie nadaje sie potem do zapisu.
  void discard() override;
  [[nodiscard]] std::vector<std::string> rotatedFiles() const override;
  void setRotationNumber(int number) override;
};
}  // namespace rdb
