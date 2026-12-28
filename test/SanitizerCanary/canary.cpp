// Kanarek UBSan (#258). Program celowo wykonuje zachowanie nieokreslone. Build z UBSan ma je
// zglosic i zatrzymac proces; gdy program dochodzi do `return 0`, straz nie dziala.
// Uruchamia go expect_stop.cmake, osobno dla kazdego przypadku.
#include <climits>
#include <cstdio>
#include <cstring>

int main(int argc, char *argv[]) {
  if (argc == 2 && std::strcmp(argv[1], "float-cast-overflow") == 0) {
    // Konwersja z C-01 (#245): ujemny double na typ bez znaku. `volatile`, zeby kompilator
    // nie policzyl jej sam.
    volatile double outside = -2.5;
    const auto value        = static_cast<unsigned int>(outside);
    std::printf("float-cast-overflow: konwersja przeszla, wynik %u\n", value);
    return 0;
  }
  if (argc == 2 && std::strcmp(argv[1], "signed-integer-overflow") == 0) {
    volatile int top = INT_MAX;
    const int value  = top + 1;
    std::printf("signed-integer-overflow: dodawanie przeszlo, wynik %d\n", value);
    return 0;
  }
  std::fprintf(stderr, "uzycie: %s float-cast-overflow|signed-integer-overflow\n", argv[0]);
  return 2;
}
