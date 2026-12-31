#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "rdb/error.hpp"

/* Licznik rotacji archiwow planu z dyrektywa :ROTATION. Wartosc trzyma w pliku wskazanym
   przez ta dyrektywe (nazwa przychodzi w konstruktorze).
   Konstruktor wczytuje numer N biezacej sesji i od razu, przez plik tymczasowy i rename,
   zapisuje N+1 - numer jest zarezerwowany, zanim powstanie jakiekolwiek archiwum. Po
   zakonczeniu sesji archiwa nosza przyrostek .old<N>.
   - brak pliku = rotacja 0 (pierwsze uzycie),
   - plik, ktorego nie da sie odczytac albo ktorego tresc nie jest nieujemna liczba = Errc::IO,
   - nieudana rezerwacja N+1 = Errc::IO.
   Wadliwa tresc odrzuca jako blad planu (K2) wczesniej sprawdzenie checkRotationCounter() - tutaj,
   po punkcie bez powrotu, znaczy juz zmiane pliku po tym sprawdzeniu.
   Uzasadnienie przy load() i save() w persistentCounter.cpp.
*/

/// Obiekt klasy PersistentCounter powinien:
/// - [persistentcounter.persistent-counter.1~2] przez read rozróżniać brak pliku (Missing), wartość (Value), plik, którego nie da się sprawdzić, otworzyć lub odczytać (Unreadable) oraz treść, która po obcięciu końcowych białych znaków nie jest w całości liczbą całkowitą z zakresu [0, INT_MAX) (Invalid), podając w detail przyczynę albo rozmiar i początek treści; INT_MAX odrzucać przed rezerwacją N+1.
/// - [persistentcounter.persistent-counter.2~1] traktować brak pliku jako numer rotacji 0 wyłącznie wtedy, gdy brak został potwierdzony, a nie gdy samo sprawdzenie istnienia się nie powiodło.
/// - [persistentcounter.persistent-counter.3~1] w create wczytywać numer N bieżącej sesji i przed zwróceniem obiektu zapisywać N+1, tak aby numer był zarezerwowany przed powstaniem pierwszego archiwum.
/// - [persistentcounter.persistent-counter.4~1] zwracać z create Errc::IO dla pliku Unreadable lub Invalid oraz dla nieudanej rezerwacji N+1, nie zastępując numeru wartością zgadniętą.
/// - [persistentcounter.persistent-counter.5~1] zapisywać nową wartość przez plik tymczasowy w tym samym katalogu, z fsync pliku przed atomowym rename i fsync katalogu po nim, tak aby każdy odczyt widział starą albo nową wartość, a nigdy plik pusty.
///   Kontrola strukturalna: plik tymczasowy jest w katalogu celu, a podmianę wykonuje filesystem::rename; test nie symuluje utraty zasilania. Kolejność z rename i awaria rename są pomijane, gdy sonda renameInterposed() wykaże, że biblioteka standardowa omija podmianę rename (Darwin); na Linuksie taki wynik sondy jest błędem testu.
/// - [persistentcounter.persistent-counter.6~1] po nieudanym zapisie lub rename usuwać plik tymczasowy, a porażkę fsync katalogu po udanym rename zgłaszać w logu bez odmowy.
/// - [persistentcounter.persistent-counter.7~1] przez getCount zwracać numer bieżącej sesji N.
/// - [persistentcounter.persistent-counter.8~1] przez filename zwracać ścieżkę podaną w create.
/// - [persistentcounter.persistent-counter.9~1] przez skipTo zapisywać numer następnej sesji jednym zapisem według zasad z punktów 5 i 6, a po nieudanym zapisie zwracać Errc::IO.
/// - [persistentcounter.persistent-counter.10~1] przez freeArchiveNumber zwracać podany numer, gdy żaden z plików nie ma archiwum pod tym numerem, a dla numeru zajętego albo ujemnego - pierwszy wolny spośród numerów rezerwowanych kolejno w liczniku; błąd rezerwacji zwracać.
class PersistentCounter {
 public:
  /// Odczyt pliku licznika bez rezerwacji numeru. Rozdziela przyczyne: brak pliku jest stanem
  /// poprawnym, nieudane sprawdzenie, otwarcie lub odczyt to srodowisko (K4), a odczytana w
  /// calosci tresc, ktora nie jest nieujemna liczba, to wadliwy stan wejsciowy planu (K2).
  /// @requirements-exempt Reading: Wynik odczytu licznika: stan, wartosc i diagnostyka.
  struct Reading {
    enum class State : std::uint8_t { Missing, Value, Unreadable, Invalid };
    State state{State::Missing};
    int value{0};
    std::string detail;  ///< Unreadable: operacja i przyczyna; Invalid: rozmiar i poczatek tresci
  };
  [[nodiscard]] static Reading read(const std::string &filename);

  /// Wczytuje numer biezacej sesji i rezerwuje nastepny. Odmowa jak w opisie wyzej.
  [[nodiscard]] static rdb::Result<std::unique_ptr<PersistentCounter>> create(std::string initFilename);

  /// Nastepna sesja dostanie numer @p number: pomija numery, ktore nosza juz istniejace archiwa (#740).
  [[nodiscard]] static rdb::Result<> skipTo(const std::string &filename, int number);

  /// Jeden numer archiwum dla wszystkich @p files (nazwy robocze): @p number, a gdy zajety - nowy, z licznika.
  [[nodiscard]] static rdb::Result<int> freeArchiveNumber(const std::vector<std::string> &files, int number,
                                                          const std::string &counterFile);
  [[nodiscard]] int getCount() const;
  [[nodiscard]] const std::string &filename() const;

 private:
  explicit PersistentCounter(std::string initFilename);
  int count_{0};
  std::string persistentCounterFilename_;
  [[nodiscard]] rdb::Result<> load();
  [[nodiscard]] bool save(int value) const;
};
