#pragma once

#include <memory>
#include <vector>

#include "descriptor.hpp"
#include "faccposix.hpp"
#include "faccposixshd.hpp"
#include "retention.hpp"
#include "storageRotation.hpp"

/// @brief Klasa groupFile udostępnia magazyn rekordów podzielony na segmenty zgodnie z polityką retencji.
///
/// Obiekt klasy groupFile powinien:
/// - [fagrp.group-file.1~1] tworzyć i utrzymywać segmenty o pojemności określonej przez retention_.capacity,
/// - [fagrp.group-file.2~1] przy dodatnim retention_.segments ograniczać liczbę segmentów otwartych w grupie do tego limitu;
///   podczas dopisywania nowego segmentu usuwać najstarszy po przekroczeniu limitu; zero oznacza brak limitu,
/// - [fagrp.group-file.3~1] umożliwiać tryb bez retencji, w którym wszystkie rekordy są przechowywane w pojedynczym pliku,
/// - [fagrp.group-file.4~1] realizować operacje read i write zgodnie z interfejsem FileInterface, kierując je do właściwego segmentu,
/// - [fagrp.group-file.5~1] przy odczycie i update traktować position jako offset w bajtach; dla magazynu segmentowanego
///   wyznaczać indeks rekordu przez position / recordSize_, a następnie segment i lokalny offset w bajtach,
/// - [fagrp.group-file.6~1] propagować parametr nullBitset do segmentu T bez własnego przechowywania informacji o wartościach null,
/// - [fagrp.group-file.7~1] obsługiwać dopisywanie rekordów oraz aktualizację istniejącego rekordu w odpowiednim segmencie,
/// - [fagrp.group-file.8~1] zwracać przez count() logiczną liczbę rekordów uwzględniającą także rekordy znajdujące się wcześniej w usuniętych segmentach,
/// - [fagrp.group-file.9~1] zwracać przez name() nazwę bieżącego segmentu, gdy retencja jest aktywna, albo nazwę bazową pliku w trybie bez retencji,
/// - [fagrp.group-file.10~1] raportować przez hasShadow() mechanizm cienia swoich segmentów T (grupa nie dodaje własnego pliku cienia),
/// - [fagrp.group-file.11~1] obsługiwać purge wywołane przez write(nullptr, ..., 0), resetując stan obiektu i odtwarzając pusty segment gotowy do dalszego zapisu,
/// - [fagrp.group-file.12~1] przy tworzeniu obiektu odtwarzać stan grupy na podstawie istniejących plików segmentów, wybierając
///   spójny końcowy fragment sekwencji ograniczony dodatnim limitem retention_.segments i rekonstruując removedSegments_,
/// - [fagrp.group-file.13~1] przy odtwarzaniu stanu pozostawiać bez zmian pliki segmentów pominięte przy wyborze tego fragmentu,
/// - [fagrp.group-file.14~1] zwracać przez firstRetained() indeks pierwszego rekordu najstarszego zachowanego segmentu,
/// - [fagrp.group-file.15~1] dla numeru archiwum innego niż kLiveFile odtwarzać grupę z segmentów `<nazwa>_segment_<n>.old<archive>` tylko do odczytu; brak takich segmentów zgłaszać przez initializationError() bez tworzenia plików, a każdy zapis i purge odrzucać z EROFS,
/// - [fagrp.group-file.16~1] przez discard() i purge usuwać razem z cieniami wszystkie segmenty grupy, także pominięte przy odtwarzaniu stanu,
/// - [fagrp.group-file.17~1] przez rotatedFiles() podawać pliki wszystkich otwartych segmentów z cieniami, a setRotationNumber() stosować do nich i do segmentów zakładanych później.
///
/// @note Klasa zarządza segmentacją i retencją, ale nie interpretuje zawartości rekordów ani semantyki null.
/// @note Pozycje wskazujące rekordy należące do już usuniętych segmentów są traktowane jako niedostępne do odczytu i aktualizacji.

namespace rdb {

template <typename T = posixBinaryFileWithShadow>
class groupFile : public FileInterface {
  std::string filename_;
  std::string currentFilename_;
  Descriptor descriptor_;
  const ssize_t recordSize_;

  retention_t retention_{.segments = 0, .capacity = 0};

  std::vector<std::unique_ptr<T>> vec_;
  std::vector<size_t> skippedSegments_;  // istnieja na dysku, ale nie weszly do grupy przy odtwarzaniu stanu

  size_t writeCount_     = 0;
  size_t currentSegment_ = 0;

  size_t removedSegments_ = 0;

  int percounter_;
  int archive_;
  // Tylko bez retencji: segment `<nazwa>_segment_N` to nazwa zlozona przez silnik, nie REF wolajacego (#374).
  bool followFinalLink_;
  std::string initializationError_;
  int initializationErrno_{0};

 public:
  groupFile(std::string_view fileName, const Descriptor &descriptor, const retention_t &retention, int percounter,
            bool followFinalLink = false, int archive = kLiveFile);
  ~groupFile() override;

  using FileInterface::read;
  using FileInterface::write;
  // Wirtualne skladowe instancjuje JAWNIE `template class groupFile<...>` na koncu fagrp.cc,
  // wiec nie zaleza od tego, czy dany kompilator instancjuje je niejawnie - a o to pyta
  // portability-template-virtual-member-function przy `extern template` nizej.
  // NOLINTBEGIN(portability-template-virtual-member-function)
  ssize_t write(const uint8_t *ptrData, const std::vector<bool> &nullBitset, size_t position) override;
  ssize_t read(uint8_t *ptrData, std::vector<bool> &nullBitset, size_t position) override;
  void discard() override;
  [[nodiscard]] std::vector<std::string> rotatedFiles() const override;
  void setRotationNumber(int number) override;
  ssize_t purge();

  auto name() -> std::string & override;
  [[nodiscard]] Result<size_t> count() override;
  [[nodiscard]] const std::string &initializationError() const override { return initializationError_; }
  [[nodiscard]] int initializationErrno() const override { return initializationErrno_; }
  [[nodiscard]] bool hasShadow() const override { return !vec_.empty() && vec_.front()->hasShadow(); }
  [[nodiscard]] size_t firstRetained() const override { return removedSegments_ * retention_.capacity; }
  // NOLINTEND(portability-template-virtual-member-function)
};

/// DEKLARACJA instancjacji, nie definicja - definicja stoi na koncu fagrp.cc, za
/// cialami metod.
///
/// Wczesniej bylo tu `template class groupFile<...>;`, czyli DEFINICJA instancjacji
/// w miejscu, w ktorym widac same deklaracje skladowych. Standard nie kaze tego
/// zglaszac, wiec kompilator po prostu nie emituje cial, ktorych nie widzi, i czy
/// symbole powstana, zalezy od tego, KIEDY dany kompilator wykonuje instancjacje.
/// GCC odklada ja do konca jednostki, wiec w fagrp.cc trafiala juz na definicje
/// nizej i symbole powstawaly. Clang instancjuje w miejscu zapisu - a tam nie ma
/// jeszcze czego instancjowac - wiec konstruktor groupFile nie powstawal w ogole
/// i jedenascie celow nie linkowalo sie na ten jeden brakujacy symbol.
///
/// `extern template` mowi wprost to, co i tak jest prawda: tej instancjacji nie
/// rob tutaj, ona jest gdzie indziej. Poza korzysciami z poprawnosci oszczedza tez
/// kazdej jednostce prob instancjacji.
extern template class groupFile<posixBinaryFileWithShadow>;
extern template class groupFile<posixBinaryFile>;
}  // namespace rdb
