#!/bin/bash
# Test sprawdza dokladny zestaw plikow oraz pelny tekst not licencyjnych
# w pakiecie DEB i archiwum przenosnym TGZ. Przy RDB_RQL2SVG=OFF obie paczki
# zawieraja wylacznie noty silnika i pomijaja binarke oraz dokumentacje rql2svg.
#
# Pakietu ŹRÓDŁOWEGO nie ma - został wyłączony, bo jego zawartość była
# nieprawdziwa (brakowało w nim rdzenia silnika), a ta kontrola tego nie
# wykrywała: sprawdzała wyłącznie nieobecność artefaktów, nigdy obecność
# źródeł. Powód i warunki powrotu opisuje komentarz przy CPACK_SOURCE_* w
# głównym CMakeLists.txt.
# $1 = izolowany katalog wyjściowy, $2 = CMAKE_BINARY_DIR (z konfiguracjami CPack),
# $3 = RDB_RQL2SVG (ON/OFF), $4 = katalog zrodlowy projektu.
set -eo pipefail

OUT="$1"
CFG="$2/CPackConfig.cmake"
case "$3" in
  ON) WITH_RQL2SVG=1 ;;
  OFF) WITH_RQL2SVG=0 ;;
  *) echo "BŁĄD: trzeci argument (RDB_RQL2SVG) musi byc ON albo OFF, jest '$3'"; exit 2 ;;
esac
rm -rf "$OUT"
mkdir -p "$OUT"
test -f "$CFG"
NOTICES=share/doc/retractordb/THIRD-PARTY-NOTICES.md
{
  cat "$4/src/THIRD-PARTY-NOTICES.md"
  if [ "$WITH_RQL2SVG" = 1 ]; then
    printf '\n---\n\n'
    cat "$4/tools/rql2svg/THIRD-PARTY-NOTICES.md"
  fi
} > "$OUT/expected-notices.md"

# Pliki rql2svg (tools/rql2svg/CMakeLists.txt) w ukladzie wzglednym wobec prefiksu.
RQL2SVG_FILES=""
if [ "$WITH_RQL2SVG" = 1 ]; then
  RQL2SVG_FILES=$(printf '%s\n' \
    bin/rql2svg \
    share/doc/retractordb/rql2svg/README.md)
fi

# Dokładny, wymagany zestaw plików w pakiecie binarnym (bez katalogów).
EXPECTED=$( (printf '%s\n' \
  usr/bin/xqry \
  usr/bin/xretractor \
  usr/bin/xtrdb \
  usr/lib/systemd/system/xretractor.service \
  usr/libexec/retractordb/xretractor-stop-post \
  usr/share/doc/retractordb/LICENSE \
  "usr/$NOTICES" \
  usr/share/retractordb/retractor.toml \
  usr/share/retractordb/retractor.toml.example \
  usr/share/retractordb/service.env.example
  printf '%s\n' "$RQL2SVG_FILES" | sed -n 's|^.|usr/&|p') | sort)

assert_exact() { # $1 = opis pakietu, $2 = lista plików (po jednym na linię)
  got=$(printf '%s\n' "$2" | sort)
  if [ "$got" != "$EXPECTED" ]; then
    echo "BŁĄD: $1 ma inny zestaw plików niż wymagany (< wymagane, > faktyczne):"
    diff <(printf '%s\n' "$EXPECTED") <(printf '%s\n' "$got") || true
    exit 1
  fi
}

# --- Pakiet binarny: DEB (wymaga dpkg-deb do inspekcji zawartości) ---
if command -v dpkg-deb >/dev/null 2>&1; then
  cpack -G DEB -B "$OUT" --config "$CFG"
  DEB=$(ls "$OUT"/*.deb | head -1)
  test -n "$DEB"
  assert_exact "DEB" "$(dpkg-deb -c "$DEB" | awk '$1 !~ /^d/ {print $NF}' | grep -oE 'usr/.*')"
  dpkg-deb -x "$DEB" "$OUT/unpacked"
  cmp "$OUT/expected-notices.md" "$OUT/unpacked/usr/$NOTICES"
  HELPER="$OUT/unpacked/usr/libexec/retractordb/xretractor-stop-post"
  test -x "$HELPER"
  cmp "$HELPER" "$2/xretractor-stop-post"
  grep -Fxq 'ExecStopPost=/usr/libexec/retractordb/xretractor-stop-post ${RETRACTOR_QUERY_FILE}' \
    "$OUT/unpacked/usr/lib/systemd/system/xretractor.service"
  # rql2svg jest samodzielna binarka (D46): pakiet nie zaleca juz python3.
  if [ -n "$(dpkg-deb -f "$DEB" Recommends)" ]; then
    echo "BŁĄD: DEB ma pole Recommends: $(dpkg-deb -f "$DEB" Recommends)"
    exit 1
  fi
  if [ "$WITH_RQL2SVG" = 1 ]; then
    "$OUT/unpacked/usr/bin/rql2svg" -h >/dev/null
  fi
else
  echo "POMINIĘTO weryfikację pakietu binarnego: brak dpkg-deb"
fi

# Archiwum przenosne zawiera CLI, licencje i sciezki wzgledne wobec prefiksu.
PORTABLE="$OUT/portable"
mkdir -p "$PORTABLE"
cpack -G TGZ -B "$PORTABLE" --config "$CFG" \
  -D CPACK_COMPONENTS_ALL=portable \
  -D CPACK_PACKAGING_INSTALL_PREFIX=/ \
  -D CPACK_PACKAGE_FILE_NAME=retractordb-portable-test
ARCHIVE="$PORTABLE/retractordb-portable-test.tar.gz"
test -f "$ARCHIVE"
PORTABLE_EXPECTED=$( (printf '%s\n' bin/xqry bin/xretractor bin/xtrdb share/doc/retractordb/LICENSE "$NOTICES" share/retractordb/retractor.toml
  printf '%s\n' "$RQL2SVG_FILES" | sed '/^$/d') | sort)
PORTABLE_GOT=$(tar -tzf "$ARCHIVE" | grep -v '/$' | sort)
if [ "$PORTABLE_GOT" != "$PORTABLE_EXPECTED" ]; then
  echo "ERROR: portable archive has unexpected files:"
  diff <(printf '%s\n' "$PORTABLE_EXPECTED") <(printf '%s\n' "$PORTABLE_GOT") || true
  exit 1
fi
tar -xOzf "$ARCHIVE" "$NOTICES" | cmp "$OUT/expected-notices.md" -

echo "packaging artifact check OK"
