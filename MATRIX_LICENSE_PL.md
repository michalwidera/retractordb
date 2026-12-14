# Siatka zgodności licencyjnej RetractorDB

[English version](MATRIX_LICENSE_EN.md)

Kod RetractorDB jest objęty [licencją MIT](LICENSE). Licencje użytych składników dopuszczają ich dystrybucję razem z kodem projektu na warunkach opisanych niżej.

Wersje bezpośrednich zależności pochodzą z [`conanfile.py`](conanfile.py). Zależności przechodnie, narzędzia i biblioteki systemowe zależą od profilu budowy. Przed publikacją skład paczki można porównać z wynikiem `conan graph info . --format=json` dla jej profili hosta i budowy, listą bibliotek z linkera oraz zawartością gotowego artefaktu. Zakres przeglądu obejmuje programy CLI, `rql2svg` i opcjonalne wiązanie Pythona. Obrazy Dockera z narzędziami wymagają osobnego przeglądu zawartości obrazu.

## Zestawienie wszystkich komponentów

Stan na 2026-12-14. Kolumna „Gdzie trafia” mówi, czy składnik jest w artefakcie wydania. Kolumna „Zgodność z MIT” mówi, czy jego licencja pozwala rozpowszechniać go razem z kodem projektu na MIT, bez zmiany licencji kodu projektu. Szczegóły i odnośniki są w sekcjach poniżej.

| Obszar | Komponent | Licencja | Gdzie trafia | Zgodność z MIT |
| --- | --- | --- | --- | --- |
| Kod projektu | RetractorDB: silnik C++, gramatyki DESC i RQL, pakiet Pythona, `rql2svg`, skrypty, testy, dowody Lean | `MIT` | źródła i wszystkie artefakty | własny kod |
| Kod projektu | parsery wygenerowane przez ANTLR z gramatyk projektu (`src/rdb/lib/.antlr/` i katalog budowy) | wynik generatora z gramatyk projektu; kod wspólny pochodzi z runtime ANTLR (`BSD-3-Clause`, wiersz niżej) | CLI, koło | tak |
| Wkompilowane | `boost/1.91.0` | `BSL-1.0` | CLI, koło | tak, kod wynikowy bez obowiązku not |
| Wkompilowane | `antlr4-cppruntime/4.13.2` | `BSD-3-Clause` | CLI, koło | tak, z notą i licencją w dokumentacji |
| Wkompilowane | `spdlog/1.17.0` | `MIT` | CLI, koło | tak, z notą |
| Wkompilowane | `fmt/12.1.0` | `MIT` z wyjątkiem dla kodu osadzonego | CLI, koło | tak |
| Wkompilowane | `magic_enum/0.9.8` | `MIT` | CLI, koło | tak, z notą |
| Wkompilowane | `tomlplusplus/3.4.0` z dekoderem UTF-8 Hoehrmanna | `MIT` | CLI, koło | tak, z notą |
| Wkompilowane | `libbacktrace/cci.20210118` | `BSD-3-Clause` | CLI, jeśli profil włącza backend stacktrace | tak, z notą i licencją |
| Wkompilowane | `nanobind`, `robin-map` | `BSD-3-Clause`, `MIT` | koło (`_core`) | tak, z notami |
| System, dynamicznie | glibc | `LGPL-2.1-or-later` | nie: biblioteka systemu użytkownika | tak, linkowanie dynamiczne |
| System, dynamicznie | `libstdc++`, `libgcc_s` | `GPL-3.0-or-later WITH GCC-exception-3.1` | nie; w kole `manylinux` część środowiska GCC jest statyczna | tak, wyjątek GCC |
| `rql2svg` | CPython 3.13 lub 3.14 | `PSF-2.0` | binarka `rql2svg` | tak, z licencją |
| `rql2svg` | libmpdec, mimalloc, Expat, zlib | `BSD-2-Clause`, `MIT`, `MIT`, `Zlib` | binarka `rql2svg` | tak, z notami |
| `rql2svg` | bootloader i moduły ładujące PyInstallera 6.22.3 | `GPL-2.0-or-later` z Bootloader Exception | binarka `rql2svg` | tak, wyjątek obejmuje wygenerowany program |
| `rql2svg` | hook `pyi_rth_inspect` | `Apache-2.0` | binarka `rql2svg` | tak, z licencją i notami |
| Koło, osobne pakiety | `numpy`, opcjonalnie `torch` | `BSD-3-Clause` i licencje ich składników | nie: instaluje je `pip` | tak |
| Budowa | `antlr4/4.13.1` (generator), `cmake`, `b2` | `BSD-3-Clause`, `BSD-3-Clause`, `BSL-1.0` | nie | tak |
| Budowa | `openjdk/21.0.1` | `GPL-2.0-only` z `Classpath-exception-2.0` | nie: uruchamia generator ANTLR | tak, nie przechodzi na wynik |
| Budowa | GCC (kompilator) | `GPL-3.0-or-later` | nie; wynik kompilacji objęty wyjątkiem GCC | tak |
| Budowa | Conan, Ninja | `MIT`, `Apache-2.0` | nie | tak |
| Budowa `rql2svg` | PyInstaller, `pyinstaller-hooks-contrib`, `altgraph`, `packaging`, `setuptools` | `GPL-2.0-or-later` z wyjątkiem, `GPL-2.0-or-later` lub `Apache-2.0`, `MIT`, `Apache-2.0 OR BSD-2-Clause`, `MIT` | nie, poza wierszami `rql2svg` wyżej | tak |
| Budowa koła | `scikit-build-core` | `Apache-2.0` | nie | tak |
| Testy | `gtest/1.18.0` (oraz `1.17.0` w cache obrazu CI), `pytest` | `BSD-3-Clause`, `MIT` | nie | tak |
| Narzędzia deweloperskie | `cmakelang`, Valgrind, cppcheck, ccache, GDB, ShellCheck, lcov | `GPL-3.0`, `GPL-2.0-or-later`, `GPL-3.0-or-later`, `GPL-3.0-or-later`, `GPL-3.0-or-later`, `GPL-3.0-or-later`, `GPL-2.0-or-later` | nie: osobne programy | tak, nie dotykają kodu projektu |
| Narzędzia deweloperskie | mold, clang-format i clang-tidy, gcovr, ripgrep, Graphviz | `MIT`, `Apache-2.0 WITH LLVM-exception`, `BSD-3-Clause`, `MIT OR Unlicense`, `EPL-1.0` | nie: osobne programy | tak |
| Dowody Lean | Lean 4 v4.36.0, Mathlib, Batteries, Aesop, Qq, ProofWidgets, Plausible, LeanSearchClient, importGraph, Verso, SubVerso, illuminate | `Apache-2.0` | nie: pobiera je `lake` | tak |
| Dowody Lean | `Cli`, `MD4Lean` | `MIT` | nie: pobiera je `lake` | tak |
| Obraz CI | `micwide/buildenv-retractordb` w Docker Hub: Debian trixie z narzędziami z tabeli i cache Conana | licencje pakietów Debiana, w tym GPL | publiczny obraz | poza zakresem oceny, patrz niżej |

## Ocena końcowa

**Licencja projektu: poprawna.** Kod w repozytorium jest kodem projektu na MIT. W drzewie jest jeden plik licencji (`LICENSE`), nie ma katalogów z kodem obcym ani obcych nagłówków `Copyright`, a `pyproject.toml` deklaruje `license = "MIT"`.

**Zgodność składników z MIT: pełna.** Każdy składnik, który trafia do artefaktu, ma licencję permisywną (`BSL-1.0`, `BSD-2-Clause`, `BSD-3-Clause`, `MIT`, `Zlib`, `PSF-2.0`, `Apache-2.0`) albo copyleft, który nie obejmuje kodu projektu. Wyjątek GCC i Bootloader Exception PyInstallera obejmują program wynikowy, a glibc na `LGPL` jest linkowana dynamicznie i nie jest dołączana. Copyleft narzędzi budowy i narzędzi deweloperskich (GCC, OpenJDK, `cmakelang`, Valgrind) nie przechodzi na wynik, bo te programy nie są w nim zawarte. Żaden składnik nie wymaga udostępnienia kodu RetractorDB na innej licencji niż MIT.

Licencja MIT dotyczy kodu projektu. Paczka binarna łączy go ze składnikami, które zachowują własne licencje, dlatego niesie ich noty.

**Wykonanie obowiązku not w artefaktach:**

| Artefakt | Stan | Co brakuje albo co sprawdza |
| --- | --- | --- |
| Paczki CLI `.deb` i `.tar.gz` od 0.1.15 | spełnione | `share/doc/retractordb/THIRD-PARTY-NOTICES.md` z notami silnika i `rql2svg`; pełny tekst sprawdza test `packaging` |
| Paczki CLI do 0.1.14 włącznie (GitHub Releases) | niespełnione | tylko `LICENSE` projektu; brak not m.in. runtime ANTLR (`BSD-3-Clause` wymaga ich w dokumentacji dystrybucji binarnej), spdlog, fmt, magic_enum i toml++ |
| Koła od 0.1.15 | spełnione | w `dist-info/licenses/` `LICENSE`, noty silnika (`src/THIRD-PARTY-NOTICES.md`) i noty modułu Pythona (`src/python/THIRD-PARTY-NOTICES.md`); obecność plików i wpisów `License-File` sprawdza test cibuildwheel przy każdym kole |
| Koła 0.1.12 i 0.1.14 (PyPI, GitHub Releases) | niespełnione | w `dist-info/licenses/` tylko `LICENSE`, a `_core` zawiera statycznie m.in. Boost, runtime ANTLR, spdlog, fmt, magic_enum, toml++, nanobind i robin-map |
| Obraz CI w Docker Hub | nieoceniony | obraz z programami na GPL (GCC, Valgrind, GDB, OpenJDK w cache Conana) niesie obowiązek udostępnienia ich źródeł, np. przez odesłanie do źródeł Debiana i Conana; wymaga osobnego przeglądu |

**Werdykt.** Projekt jest poprawnie licencjonowany na MIT, a licencje wszystkich jego składników są z MIT zgodne. Braki dotyczą wykonania warunków licencji w już wydanych artefaktach, a nie zgodności licencji. Stan trzech spraw do zamknięcia:

1. Noty składników w kole: zamknięte od 0.1.15. `license-files` w `pyproject.toml` wymienia `LICENSE`, noty silnika i [noty modułu `_core`](src/python/THIRD-PARTY-NOTICES.md), a test cibuildwheel sprawdza je w każdym kole. Koła 0.1.12 i 0.1.14 zostają bez not.
2. Noty do wydań 0.1.14 i wcześniejszych, np. `THIRD-PARTY-NOTICES.md` dołączony jako dodatkowy plik do istniejących wydań.
3. Przegląd obrazu CI pod kątem obowiązków GPL.

Zestawienie jest techniczną inwentaryzacją składników i warunków ich licencji, sporządzoną na podstawie repozytorium, grafu Conana i zawartości artefaktów. Nie jest opinią prawną.

## Silnik i narzędzia CLI

| Komponent | Licencja | Użycie i warunki dystrybucji |
| --- | --- | --- |
| `boost/1.91.0` | `BSL-1.0` | Nagłówki (w tym Boost.JSON) i biblioteki statyczne, m.in. Boost.Container, ProgramOptions, Regex i Stacktrace. Przy dystrybucji nagłówków lub źródeł zachować treść licencji i noty. Sam kod wynikowy korzysta z wyjątku w BSL. [Licencja Boost](https://www.boost.org/LICENSE_1_0.txt) |
| `antlr4-cppruntime/4.13.2` | `BSD-3-Clause` | Środowisko wykonawcze parserów DESC i RQL, linkowane statycznie. W dystrybucji binarnej dołączyć pełny tekst licencji z notami i wyłączeniem odpowiedzialności. [Licencja ANTLR 4.13.2](https://github.com/antlr/antlr4/blob/4.13.2/LICENSE.txt) |
| `spdlog/1.17.0` | `MIT` | Logowanie. Kod z nagłówków może trafić do programów, więc przy ich dystrybucji zachować notę i treść licencji. [Licencja spdlog](https://github.com/gabime/spdlog/blob/v1.17.0/LICENSE) |
| `fmt/12.1.0` | `MIT` z wyjątkiem dla osadzonego kodu wynikowego | Zależność przechodnia spdlog, dostępna także jako osobny cel CMake. Wyjątek obejmuje fragmenty osadzone podczas kompilacji własnego kodu. Przy dystrybucji samej biblioteki lub jej źródeł stosować warunki licencji pakietu. [Licencja fmt 12.1.0](https://github.com/fmtlib/fmt/blob/12.1.0/LICENSE) |
| `magic_enum/0.9.8`, `0.9.7` w dodatkowym cache obrazu CI | `MIT` | Kod z nagłówków używany m.in. do zamiany wartości `enum` na nazwy. Zachować notę i treść licencji także przy dystrybucji binariów zawierających ten kod. [Licencja 0.9.8](https://github.com/Neargye/magic_enum/blob/v0.9.8/LICENSE), [licencja 0.9.7](https://github.com/Neargye/magic_enum/blob/v0.9.7/LICENSE) |
| `tomlplusplus/3.4.0` | `MIT` | Kod z nagłówków do wczytywania konfiguracji TOML. Zachować notę i treść licencji także przy dystrybucji binariów zawierających ten kod. [Licencja toml++](https://github.com/marzer/tomlplusplus/blob/v3.4.0/LICENSE) |
| `libbacktrace/cci.20210118` | `BSD-3-Clause` | Zależność przechodnia backendu `boost_stacktrace_backtrace`. Jeśli kod biblioteki trafia do binariów danego profilu, dołączyć pełny tekst licencji z notami i wyłączeniem odpowiedzialności z pliku `licenses/LICENSE` użytego pakietu Conana. [Licencja libbacktrace](https://github.com/ianlancetaylor/libbacktrace/blob/master/LICENSE) |

Linuksowy `xretractor` w sprawdzonej konfiguracji x86-64 korzysta z systemowych bibliotek glibc (`libc`, `libm`) i środowiska GCC (`libstdc++`, `libgcc_s`) jako bibliotek współdzielonych. Glibc jest głównie objęta `LGPL-2.1-or-later`. Sekcja 6 LGPL 2.1 opisuje warunki dystrybucji programów linkowanych z biblioteką, w tym wariant z wymienną biblioteką współdzieloną. Kod środowiska GCC objęty wyjątkiem ma warunki `GPL-3.0-or-later WITH GCC-exception-3.1`. Przy dołączaniu tych bibliotek do pakietu lub obrazu trzeba też spełnić warunki dystrybucji samych bibliotek. Na macOS odpowiednie funkcje POSIX zapewnia systemowy `libSystem`. [Pakiet glibc w Debianie i jego noty](https://packages.debian.org/trixie/libc6), [LGPL 2.1](https://spdx.org/licenses/LGPL-2.1-or-later.html), [wyjątek GCC](https://www.gnu.org/licenses/gcc-exception-3.1-faq.html)

## Narzędzia budowy i testów z grafu Conan

| Komponent | Licencja | Użycie i warunki dystrybucji |
| --- | --- | --- |
| `gtest/1.18.0`, `1.17.0` w dodatkowym cache obrazu CI | `BSD-3-Clause` | GoogleTest i GoogleMock służą do testów. Obowiązki BSD dotyczą dystrybucji zawierającej te komponenty, np. obrazu z pakietami w cache. [Licencja 1.18.0](https://github.com/google/googletest/blob/v1.18.0/LICENSE), [licencja 1.17.0](https://github.com/google/googletest/blob/v1.17.0/LICENSE) |
| `antlr4/4.13.1` | `BSD-3-Clause` dla ANTLR | Generator parserów. Przy dystrybucji `antlr-complete.jar` sprawdzić także licencje bibliotek dołączonych do JAR. [Licencja ANTLR 4.13.1](https://github.com/antlr/antlr4/blob/4.13.1/LICENSE.txt) |
| `openjdk/21.0.1` | `GPL-2.0-only` z wyjątkami `Classpath-exception-2.0` i `OpenJDK-assembly-exception-1.0` w zakresie wskazanym przez OpenJDK | Java uruchamia generator ANTLR w trakcie budowy. Binarne CLI zawiera parsery skompilowane z C++ i korzysta z runtime C++ ANTLR. Przy dystrybucji samego JDK, także w obrazie, zachować jego pliki licencyjne i spełnić obowiązki GPL dotyczące udostępnienia odpowiadających źródeł. [Receptura OpenJDK](https://github.com/conan-io/conan-center-index/blob/master/recipes/openjdk/all/conanfile.py), [GPL 2.0 § 3](https://spdx.org/licenses/GPL-2.0-only.html) |
| `b2/[>=5.2 <6]` w sprawdzonej recepturze Boost | `BSL-1.0` dla B2 | Buduje Boost. W sprawdzonych cache występują `5.4.2` i `5.5.3`. Przy dystrybucji B2 uwzględnić też noty składników z jego pakietu, np. nlohmann/json. [Receptura Boost](https://github.com/conan-io/conan-center-index/blob/master/recipes/boost/all/conanfile.py), [licencja B2](https://github.com/boostorg/build/blob/develop/LICENSE.txt) |
| `cmake/[>=4.4.2]` | `BSD-3-Clause` dla CMake | Konfiguracja budowy i CPack. `4.4.2` to dolna granica receptury. Sprawdzony profil obrazu wydania korzysta z `4.5.1` jako narzędzia platformy. Przy dystrybucji samego narzędzia uwzględnić licencje bibliotek z danego pakietu CMake. [Licencje CMake](https://cmake.org/licensing/) |

## `tools/rql2svg`

### Kod, zasoby i programy zewnętrzne

| Składnik katalogu | Użycie i zakres dystrybucji |
| --- | --- |
| `bin/rql2svg`, `rql2svg.py`, `plan.py`, `source.py`, `graph.py`, `layout.py`, `state.py`, `render.py` | Kod RetractorDB na MIT. Importuje własne moduły i bibliotekę standardową Pythona. `plan.py` uruchamia `xretractor -c` jako osobny proces. Launcher wybiera program przez `RQL2SVG_XRETRACTOR`, sąsiednie `bin` lub `PATH`. Archiwum PyInstallera zawiera launcher i wymienione moduły. [Opis modułów](tools/rql2svg/README.md#how-it-works), [launcher](tools/rql2svg/bin/rql2svg), [parser listingu](tools/rql2svg/plan.py) |
| `drawio_lib.py` | Kod RetractorDB na MIT. Generator zapisuje własne kształty w formatach `mxlibrary` i `mxGraphModel`, korzystając z `json` i `xml.etree.ElementTree` z biblioteki standardowej. Do otwarcia wygenerowanych plików można użyć draw.io. W sprawdzonej binarce brak generatora `drawio_lib.py` oraz kodu draw.io lub mxGraph. [Generator](tools/rql2svg/drawio_lib.py) |
| `tests/` i `tests/golden/` | Testy korzystają z `unittest` oraz w części przypadków z `xretractor` lub gotowego `rql2svg`. Zawierają syntetyczne zapytania i 18 wygenerowanych wzorców SVG. W SVG znajdują się nazwy krojów i geometria rysunku. Wzorce nie zawierają osadzonych fontów ani odsyłaczy do obcej grafiki. Paczka CLI zawiera program i dokumentację narzędzia. [Testy](tools/rql2svg/README.md#tests), [reguły instalacji](tools/rql2svg/CMakeLists.txt) |
| Fontconfig, IBM Plex Mono i podgląd SVG | `fc-list` i `fc-match` są opcjonalnymi programami systemu użytkownika. Fontconfig ma własną licencję permisywną. Preferowany IBM Plex Mono jest dostępny na `OFL-1.1`. Renderer wpisuje nazwę kroju do `font-family`, a przeglądarka lub `rsvg-convert` może wyświetlić wynik jako osobne narzędzie. Żaden z tych programów ani plików fontów nie jest dołączony do `rql2svg`. [Wybór kroju](tools/rql2svg/render.py), [licencja Fontconfig](https://sources.debian.org/src/fontconfig/2.15.0-2.3/COPYING/), [licencja IBM Plex](https://github.com/IBM/plex/blob/master/LICENSE.txt) |

### Zawartość pliku wykonywalnego

[`rql2svg.spec`](tools/rql2svg/rql2svg.spec) buduje jeden plik wykonywalny PyInstallera. Przegląd objął binarkę z obrazu Debian trixie x86-64 z CPythonem 3.13 oraz binarki w testowych paczkach `.deb` i `.tar.gz` dla Linux x86-64 z CPythonem 3.14. Do sprawdzenia archiwum i modułów Pythona służy `pyi-archive_viewer -l -r bin/rql2svg`. Zależności ELF sprawdzono w samym programie i w rozpakowanych bibliotekach. Inne platformy mogą dołączać inne składniki.

| Składnik | Licencja | Użycie i warunki dystrybucji |
| --- | --- | --- |
| CPython 3.13 lub 3.14 | `PSF-2.0` i odrębne noty składników CPythona | Osadzony `libpython`, moduły biblioteki standardowej w `base_library.zip` i `PYZ.pyz` oraz rozszerzenia natywne, m.in. `_decimal`, moduły kodowania znaków, `_contextvars` i `resource`. Zachować licencje i noty właściwe dla wykorzystanej dystrybucji CPythona. [Licencje CPythona 3.13](https://docs.python.org/3.13/license.html), [licencje CPythona 3.14](https://docs.python.org/3.14/license.html) |
| libmpdec `2.5.1` | `BSD-2-Clause` | Kod biblioteki jest wbudowany w osadzony moduł `_decimal`, więc na liście bibliotek współdzielonych nie ma osobnego pliku `libmpdec`. Do paczki dołączyć notę, warunki licencji i wyłączenie odpowiedzialności. [Licencja libmpdec w CPythonie](https://docs.python.org/3.13/license.html#libmpdec) |
| mimalloc | `MIT` | Alokator skompilowany w osadzonych bibliotekach `libpython`. W konfiguracji sprawdzonych interpreterów ustawiono `WITH_MIMALLOC=1`. Do paczki dołączyć notę i tekst licencji. [Licencja mimalloc w CPythonie](https://docs.python.org/3.13/license.html#mimalloc) |
| Expat (`libexpat.so.1`) | `MIT` | Osadzona biblioteka XML, którą `libpython` wymienia w zależnościach ELF. Dołączyć jej licencję i notę. [Licencja Expat](https://github.com/libexpat/libexpat/blob/master/expat/COPYING) |
| zlib (`libz.so.1`) | `Zlib` | W archiwum jest kopia używana przez `libpython`. Bootloader wymienia też `libz.so.1` w zależnościach ELF i korzysta z biblioteki systemowej przy starcie, zanim rozpakuje archiwum. Zachować pochodzenie kodu, a przy publikacji zmodyfikowanych źródeł oznaczyć zmiany i zachować notę. [Licencja zlib](https://zlib.net/zlib_license.html) |
| Bootloader i moduły ładujące PyInstallera `6.22.3` | `GPL-2.0-or-later` z wyjątkiem Bootloader Exception | W binarce są bootloader, `pyiboot01_bootstrap` oraz `pyimod01_archive`, `pyimod02_importers` i `pyimod03_ctypes`. Wyjątek pozwala dystrybuować wygenerowaną binarkę na warunkach programu i osadzonych zależności. Przy dystrybucji samego PyInstallera obowiązuje jego licencja. [Licencja PyInstallera 6.22.3](https://github.com/pyinstaller/pyinstaller/blob/v6.22.3/COPYING.txt) |
| Hook `pyi_rth_inspect` z PyInstallera `6.22.3` | `Apache-2.0` | Moduł wykonywany przy starcie `rql2svg`. Dołączyć tekst licencji i stosowne noty, w tym odpowiednie wpisy z `NOTICE`, jeśli upstream je dostarcza. [Warunki Apache 2.0, § 4](https://www.apache.org/licenses/LICENSE-2.0) |

`rql2svg.spec` wyklucza m.in. moduły `ssl`, `bz2` i `lzma`. Zawartość archiwum i tablice zależności ELF sprawdzonych binarek potwierdzają brak OpenSSL, bzip2, xz i zstd. `libz` pozostaje zależnością opisaną w tabeli.

### Zależności pakowania i stan not

[`requirements-build.txt`](tools/rql2svg/requirements-build.txt) przypina także `pyinstaller-hooks-contrib==2026.11` (`GPL-2.0-or-later` dla standardowych hooków i `Apache-2.0` dla hooków uruchomieniowych), `altgraph==0.17.5` (`MIT`), `packaging==26.4` (`Apache-2.0 OR BSD-2-Clause`) i `setuptools==84.2.1` (`MIT`). Pakiety służą do przygotowania binarki. W sprawdzonych archiwach jedynym hookiem uruchomieniowym jest `pyi_rth_inspect` z samego PyInstallera. [Licencja hooks-contrib](https://github.com/pyinstaller/pyinstaller-hooks-contrib/blob/master/LICENSE), [metadane altgraph](https://pypi.org/project/altgraph/0.17.5/), [metadane packaging](https://pypi.org/project/packaging/26.4/), [metadane setuptools](https://pypi.org/project/setuptools/84.2.1/)

[Noty `rql2svg`](tools/rql2svg/THIRD-PARTY-NOTICES.md) zawierają licencje libmpdec i mimalloc, których brakowało w pierwotnych paczkach testowych. Przy publikacji trzeba zweryfikować noty składników CPythona względem wersji interpretera faktycznie użytej w paczce.

## Opcjonalny pakiet Pythona

| Komponent | Licencja | Użycie i warunki dystrybucji |
| --- | --- | --- |
| `nanobind>=2.0` | `BSD-3-Clause`, z kodem `robin-map` na MIT | `NB_STATIC` dołącza kod nanobind do modułu `_core`. Przy dystrybucji koła z modułem uwzględnić noty i licencje komponentów w linkowanym kodzie. [Licencja nanobind](https://github.com/wjakob/nanobind/blob/master/LICENSE), [licencja robin-map](https://github.com/Tessil/robin-map/blob/master/LICENSE) |
| `scikit-build-core>=0.11` | `Apache-2.0` | Backend budowy koła zadeklarowany w [`pyproject.toml`](pyproject.toml). [Licencja scikit-build-core](https://github.com/scikit-build/scikit-build-core/blob/main/LICENSE) |
| `numpy>=1.23`, opcjonalnie `torch>=2.0` | `BSD-3-Clause` dla kodu projektów oraz odrębne licencje komponentów ich dystrybucji | Zależności instalowane jako osobne pakiety. Odpowiednie noty trzeba uwzględnić, jeśli dystrybucja zawiera również ich koła. [Licencja NumPy](https://github.com/numpy/numpy/blob/main/LICENSE.txt), [licencje PyTorch](https://github.com/pytorch/pytorch/blob/main/LICENSE) |

## Stan pakowania

- CMake instaluje `share/doc/retractordb/LICENSE` oraz `share/doc/retractordb/THIRD-PARTY-NOTICES.md` w paczkach CLI `.deb` i `.tar.gz`. Wspólny plik powstaje z [not silnika](src/THIRD-PARTY-NOTICES.md) i, jeśli w paczce jest `rql2svg`, z [not tego narzędzia](tools/rql2svg/THIRD-PARTY-NOTICES.md).
- Koła od `0.1.15` mają w `dist-info/licenses/` trzy pliki z `license-files` w [`pyproject.toml`](pyproject.toml), pod ścieżkami z repozytorium: `LICENSE`, `src/THIRD-PARTY-NOTICES.md` (noty silnika, to samo źródło co w paczkach CLI) i `src/python/THIRD-PARTY-NOTICES.md` (nanobind i robin-map). `METADATA` wymienia wszystkie trzy w `License-File`. Test cibuildwheel (`tool.cibuildwheel.test-command`) sprawdza je przez `importlib.metadata` w zainstalowanej dystrybucji, więc koło bez któregoś z nich nie przechodzi. Sprawdzono na kołach Linux x86-64 (cp310, cp311, cp312-abi3) zbudowanych 2026-12-14; koła aarch64 powstają z tego samego `pyproject.toml`, a ten sam test sprawdza je przy budowie. Sprawdzone koło `0.1.14` dla Linux x86-64 (`abi3`) zawiera tylko plik `LICENSE` projektu.
- Przy zmianie profilu, wersji lub platformy porównać noty `rql2svg` z zawartością gotowej binarki i licencjami dołączonych pakietów. Dotyczy to również pełnych not i licencji dystrybucji CPythona z danego systemu.
