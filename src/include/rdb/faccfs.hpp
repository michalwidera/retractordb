#pragma once

#include <memory>

#include "descriptor.hpp"
#include "fainterface.hpp"

namespace rdb {
/// @brief Implementacja prostego magazynu binarnego otwierającego plik osobno przy każdej operacji.
///
/// Obiekt klasy genericBinaryFile powinien:
/// - [faccfs.generic-binary-file.1~1] realizować odczyt i zapis rekordów binarnych o długości wyznaczonej przez `Descriptor`,
/// - [faccfs.generic-binary-file.2~1] implementować interfejs `FileInterface`,
/// - [faccfs.generic-binary-file.3~1] obsługiwać dopisywanie danych przy `position == std::numeric_limits<size_t>::max()`,
/// - [faccfs.generic-binary-file.4~1] obsługiwać zapis i odczyt od wskazanej pozycji w pliku dla operacji update/read,
/// - [faccfs.generic-binary-file.5~1] ignorować parametr `nullBitset` przy zapisie i czyścić go przy odczycie,
/// - [faccfs.generic-binary-file.6~1] zwracać przez `count()` liczbę rekordów wynikającą z rozmiaru pliku,
/// - [faccfs.generic-binary-file.7~1] udostępniać niepolimorficzne przeciążenia bez parametru `nullBitset` przez `using FileInterface::write; using FileInterface::read;`,
/// - [faccfs.generic-binary-file.8~1] przy tworzeniu obiektu przycinać niepełny koniec istniejącego pliku do wielokrotności rozmiaru rekordu,
/// - [faccfs.generic-binary-file.9~1] po nieudanym dopisaniu przycinać plik do pełnych rekordów; rozmiar pliku odczytywać dopiero po błędzie,
/// - [faccfs.generic-binary-file.10~1] gdy urwanego końca pliku nie da się usunąć (po nieudanym dopisaniu albo przy tworzeniu obiektu), odrzucać dopisania i nadpisania z EIO aż do udanego purge; odczyt działa dalej,
/// - [faccfs.generic-binary-file.11~1] jeśli parametr `percounter` jest nieujemny, przy niszczeniu obiektu próbować przemianować plik do postaci `<nazwa>.old<percounter>`, a gdy ta nazwa jest zajęta - zostawić oba pliki bez zmian.
///
/// @note Klasa nie utrzymuje osobnych metadanych null ani dodatkowego mechanizmu trwałości poza samym zapisem do pliku.
/// @note Purge przez `write(nullptr, ..., 0)` opróżnia plik (plik pozostaje, ma 0 bajtów).
/// @note Do #374 klasa używała `std::fstream`, który nie przyjmuje O_NOFOLLOW; plik otwiera teraz
///       openStorageFile() (storageFile.hpp), a dowiązanie pod nazwą pliku daje EIO.
struct genericBinaryFile : public FileInterface {
 private:
  std::string filename_;
  const ssize_t recordSize_;
  int percounter_;
  bool followFinalLink_;
  bool writeBlocked_{false};  ///< w pliku zostal urwany rekord, ktorego nie dalo sie usunac

 public:
  /// @param followFinalLink plik danych spod REF wolajacego moze byc dowiazaniem (#374, storageFile.hpp)
  genericBinaryFile(std::string_view fileName, const Descriptor &descriptor, int percounter = -1, bool followFinalLink = false);
  ~genericBinaryFile() override;

  using FileInterface::read;
  using FileInterface::write;
  ssize_t write(const uint8_t *ptrData, const std::vector<bool> &nullBitset, size_t position) override;
  ssize_t read(uint8_t *ptrData, std::vector<bool> &nullBitset, size_t position) override;

  auto name() -> std::string & override;
  [[nodiscard]] Result<size_t> count() override;
  [[nodiscard]] std::vector<std::string> rotatedFiles() const override;
  void setRotationNumber(int number) override;

  genericBinaryFile()                                           = delete;
  genericBinaryFile(const genericBinaryFile &)                  = delete;
  const genericBinaryFile &operator=(const genericBinaryFile &) = delete;
};

}  // namespace rdb
