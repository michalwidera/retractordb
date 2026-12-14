# -*- mode: python -*-
# Binarka `rql2svg` (README.md, D46): jeden plik wykonywalny (onefile) z interpreterem i modulami
# narzedzia, bez Pythona u uzytkownika. Buduje ja tools/rql2svg/CMakeLists.txt poleceniem
#   pyinstaller rql2svg.spec --distpath <build> --workpath <build>/pyinstaller --noconfirm
# Punkt wejscia to launcher bin/rql2svg (galaz sys.frozen), moduly z tego katalogu.
#
# EXCLUDES: moduly biblioteki standardowej, ktore analiza dociaga przez importy posrednie, a
# narzedzie ich nie uzywa. Bez nich binarka nie niesie OpenSSL ani bibliotek kompresji (mniej do
# rozpakowania przy kazdym starcie i mniej licencji w THIRD-PARTY-NOTICES.md). Testy polecenia
# (tests/test_binary.py) przechodza na tej liscie; modul uzyty w przyszlosci, a wykluczony tutaj,
# konczy sie w nich ImportError. Lista musi byc dobra dla kazdego Pythona, ktorym buduje sie
# binarke, nie tylko dla lokalnego: `pathlib` w Pythonie 3.12 importuje `urllib.parse` juz przy
# zaladowaniu (3.13 i 3.14 nie), wiec wykluczony jest tylko `urllib.request` (to on ciagnie `http`,
# `email` i `ssl`), a nie caly pakiet `urllib` (manual-arm, job 1358: ModuleNotFoundError przy
# starcie binarki zbudowanej Pythonem 3.12).
import os

TOOL = SPECPATH  # noqa: F821 - zmienna wstrzykiwana przez PyInstaller
# D48: `rql2svg --version` czyta VERSION z korzenia repozytorium, w binarce z katalogu rozpakowania
# (sys._MEIPASS). CMakeLists.txt ma ten plik w DEPENDS, wiec zmiana wersji przebudowuje binarke.
VERSION = os.path.normpath(os.path.join(TOOL, "..", "..", "VERSION"))

EXCLUDES = [
    "_bz2", "_hashlib", "_lzma", "_ssl", "_zstd", "asyncio", "bz2", "compression.zstd", "email",
    "hashlib", "http", "lzma", "pydoc", "sqlite3", "ssl", "tkinter", "unittest", "urllib.request",
    "xmlrpc",
]

a = Analysis(  # noqa: F821
    [os.path.join(TOOL, "bin", "rql2svg")],
    pathex=[TOOL],
    datas=[(VERSION, ".")],
    excludes=EXCLUDES,
)
pyz = PYZ(a.pure)  # noqa: F821
exe = EXE(  # noqa: F821
    pyz,
    a.scripts,
    a.binaries,
    a.datas,
    [],
    name="rql2svg",
    console=True,
    strip=False,
    upx=False,
    runtime_tmpdir=None,
)
