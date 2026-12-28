#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace rdb {

/// @brief Zgodnosc pliku wpisow o stalym rozmiarze (`.meta`, `.meta.shadow`) z ich kompletem w pamieci wlasciciela.
///
/// Indeks jest wtorny wobec danych, wiec jego nieudany zapis nie zatrzymuje magazynu. Wpis urwany w polowie, np. przy
/// pelnym dysku, przesunalby jednak wszystkie nastepne, a wpis pominiety zanizylby liczbe rekordow (#700).
///
/// Obiekt klasy EntryTail powinien:
/// - [entrytail.entry-tail.1~1] pamiętać, ile początkowych wpisów leży w pliku w całości, i raportować przez inSync(), czy plik zawiera dokładnie te wpisy.
/// - [entrytail.entry-tail.2~1] po fellBehind() i po otwarciu pliku z niepełnym końcem uzupełniać go w catchUp(): zapisywać wpisy od pierwszego brakującego w miejscu resztki i skracać plik do ostatniego wpisu, a plik bez żadnego pełnego wpisu zapisywać od nowa razem z nagłówkiem.
/// - [entrytail.entry-tail.3~1] zapisywać brakujące wpisy porcjami i zachowywać postęp przerwanej próby, tak aby próba przy pełnym dysku nie zależała kosztem od liczby zaległych wpisów, a w pliku zostawała najwyżej jedna niepełna końcówka.
/// - [entrytail.entry-tail.4~1] ponawiać w settle() tylko własny nieudany zapis; pliku z niepełnym końcem zastanym przy otwarciu nie zmieniać, dopóki nie przybędzie wpis.
/// - [entrytail.entry-tail.5~1] logować na poziomie ERROR przejście w stan zaległości, raz na każde takie przejście.
class EntryTail {
 public:
  /// Zserializowany wpis o podanym numerze; wola go tylko catchUp(), dla wpisow brakujacych w pliku.
  using EntryBytes = std::function<std::vector<std::byte>(size_t)>;

  EntryTail(std::vector<std::byte> header, size_t entrySize);

  /// @brief Plik zawiera dokladnie @p entries wpisow; @p torn - za nimi lezy resztka albo naglowek jest niepelny.
  void matches(size_t entries, bool torn = false);
  [[nodiscard]] bool inSync() const { return state_ == State::InSync; }
  [[nodiscard]] size_t intactEntries() const { return intact_; }

  /// @brief Udane dopisanie jednego wpisu.
  void appended() { ++intact_; }

  /// @brief Wpisy od numeru @p entry zmienily sie w pamieci; plik wciaz ma ich poprzednia postac. Wolac przed catchUp().
  void changedFrom(size_t entry) { intact_ = std::min(intact_, entry); }

  /// @brief Nieudany zapis: pewne jest tylko pierwszych @p intactEntries wpisow. Czyta errno do komunikatu.
  void fellBehind(size_t intactEntries, const std::string &path);

  /// @brief Uzupelnia plik do @p total wpisow; nieudana proba zostawia stan zaleglosci.
  void catchUp(const std::string &path, size_t total, const EntryBytes &entryBytes);

  /// @brief Ostatnia proba przed zamknieciem albo archiwizacja; bez zaleglosci nie dotyka pliku.
  void settle(const std::string &path, size_t total, const EntryBytes &entryBytes);

 private:
  enum class State : std::uint8_t {
    InSync,      ///< plik zawiera dokladnie intact_ wpisow
    TornOnOpen,  ///< za intact_ wpisami lezy resztka zastana przy otwarciu
    Behind       ///< wlasny zapis sie nie udal: brakuje wpisow, moze tez zostac resztka
  };
  std::vector<std::byte> header_;
  size_t entrySize_;
  size_t intact_{0};
  State state_{State::InSync};
};

}  // namespace rdb
