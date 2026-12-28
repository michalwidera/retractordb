#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "descriptor.hpp"
#include "error.hpp"
#include "fainterface.hpp"

namespace rdb {

/// @brief Źródło deklarowane, do którego rekordy podaje proces gospodarza: ograniczona kolejka w pamięci (#718).
///
/// Obiekt klasy hostQueueRO powinien:
/// - [facchost.host-queue-ro.1~1] oddawać w read() rekordy podane przez append() w kolejności podania, z tymi samymi bajtami, niezależnie od podziału na bloki i od przeplotu append() z read().
/// - [facchost.host-queue-ro.2~1] przyjmować opcjonalną maskę NULL: jeden bajt na każde pole danych każdego rekordu, wierszami, różny od zera znaczy NULL; bez maski żadne pole nie jest NULL. Bajty pola NULL zerować, żeby wynik nie zależał od wartości pod maską.
/// - [facchost.host-queue-ro.3~1] przyjmować blok w całości albo wcale: po odmowie kolejka jest taka jak przed wywołaniem.
/// - [facchost.host-queue-ro.4~1] odmawiać przez Errc::Config bloku podanego po close(), bloku, który nie jest całkowitą liczbą rekordów, i maski o złej długości.
/// - [facchost.host-queue-ro.5~1] trzymać najwyżej recordLimit() rekordów, wyznaczonych z limitu w bajtach razem z bitami NULL; blok, który się nie mieści, odrzucać przez Errc::Config z ENOBUFS. Limit obowiązuje także przed pierwszym setLimit() (kDefaultLimitBytes).
/// - [facchost.host-queue-ro.6~1] dla pustej kolejki oddawać w read() rekord wyzerowany all-null ze statusem 0, a dla pozycji innej niż 0 taki sam rekord ze statusem EINVAL, bez zużycia rekordu z kolejki.
/// - [facchost.host-queue-ro.7~1] zgłaszać exhausted() dopiero wtedy, gdy kolejka jest zamknięta i pusta.
/// - [facchost.host-queue-ro.8~1] zliczać w count() wszystkie odczyty, jak binaryDeviceRO, bo storage porównuje tę liczbę z własnym licznikiem.
/// - [facchost.host-queue-ro.9~1] pozostawać źródłem tylko do odczytu; metoda write(...) zawsze zwraca ENOTSUP.
///
/// @note Klasa nie jest zabezpieczona przed współbieżnym użyciem: append() i slot planu szereguje host.
/// @note Brak rekordu w otwartej kolejce nie jest tu błędem. Slotu bez danych nie zaczyna Engine::step.
class hostQueueRO : public FileInterface {
 public:
  static constexpr std::size_t kDefaultLimitBytes = std::size_t{64} << 20;

  explicit hostQueueRO(std::string_view fileName, const Descriptor &descriptor);

  using FileInterface::read;
  using FileInterface::write;
  ssize_t read(uint8_t *ptrData, std::vector<bool> &nullBitset, size_t position) override;
  ssize_t write(const uint8_t *ptrData, const std::vector<bool> &nullBitset, const size_t position) override { return ENOTSUP; }

  auto name() -> std::string & override { return filename_; }
  [[nodiscard]] Result<size_t> count() override { return cnt_; }
  [[nodiscard]] bool exhausted() const override { return closed_ && pending_ == 0; }

  /// @brief Dopisuje blok rekordów: kopia, cały blok albo nic.
  [[nodiscard]] Result<> append(std::span<const uint8_t> records, std::span<const uint8_t> nulls = {});

  /// Rekordów więcej nie będzie. Rekordy już podane zostają do odczytu.
  void close() noexcept { closed_ = true; }
  [[nodiscard]] bool closed() const noexcept { return closed_; }

  /// Limit pamięci kolejki. Rekordów już przyjętych nie odrzuca.
  void setLimit(std::size_t bytes) noexcept { limitBytes_ = bytes; }
  [[nodiscard]] std::size_t recordLimit() const noexcept { return limitBytes_ / slotSize_; }
  [[nodiscard]] std::size_t pendingRecords() const noexcept { return pending_; }

 private:
  /// Pole danych: pozycja w deskryptorze (indeks w nullBitset) i miejsce w rekordzie.
  struct DataField {
    std::size_t index;
    std::size_t offset;
    std::size_t size;
  };

  std::string filename_;
  const std::size_t descriptorSize_;
  const std::size_t recordSize_;
  std::vector<DataField> fields_;
  std::size_t slotSize_{0};  ///< rekord i jego bity NULL

  std::size_t limitBytes_{kDefaultLimitBytes};
  std::vector<uint8_t> ring_;
  std::size_t slots_{0};    ///< pojemność ring_ w rekordach
  std::size_t head_{0};     ///< najstarszy rekord
  std::size_t pending_{0};  ///< rekordy czekające na odczyt
  size_t cnt_{0};
  bool closed_{false};

  [[nodiscard]] uint8_t *slot(std::size_t index) { return ring_.data() + ((head_ + index) % slots_ * slotSize_); }
  void reserve(std::size_t records);
};

}  // namespace rdb
