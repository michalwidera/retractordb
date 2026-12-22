"""#696: odczyt indeksu i przerwanie po otwarciu nie mogą zgubić ostatniego segmentu."""
# covers: metadata.meta-data.5~2, metaindexstore.meta-index-store.6~1
import os
from pathlib import Path
import re
import shutil
import signal
import struct
import subprocess
import tempfile
import time


PLAN = """DECLARE v INTEGER STREAM src, 1/10 TEXTFILE 'v.txt'
SELECT v/(v-4) STREAM out FROM src
"""


def check_index(root, records, runs):
    subprocess.run(["xretractor", "q.rql", "-r", "-f", "-k", "-m", str(records + 1)], cwd=root, check=True)
    meta = root / "out.meta"
    before = meta.read_bytes()
    summary = subprocess.check_output(["xtrdb", "-n", "-s", "out"], cwd=root, text=True)
    assert re.search(rf"Segments: {len(runs)}\s+Records: {records}\b", summary), summary
    result = subprocess.check_output(["xtrdb", "-n"], cwd=root, text=True,
                                     input="open out\nmeta\nmetaraw\nquit\n")
    assert f"total records: {records}\n" in result and f"{len(runs)} segment(s)\n" in result, result
    assert f"entries: {len(runs)}\n" in result, result
    assert [int(n) for n in re.findall(r"runs:(\d+)", result)] == runs, result
    assert [int(n) for n in re.findall(r"count:(\d+)", result)] == runs, result
    assert meta.read_bytes() == before, "odczyt zmienił plik .meta"


def interrupt_reader(root):
    meta = root / "out.meta"
    # Starsze indeksy miały niezerowy nagłówek. Samo otwarcie musi zachować także te bajty.
    before = b"12345678" + meta.read_bytes()[8:]
    meta.write_bytes(before)
    with subprocess.Popen(["xtrdb", "-n"], cwd=root, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True) as reader:
        try:
            # Wynik size potwierdza zakończenie open. Otwarte stdin zatrzymuje sesję przed quit.
            reader.stdin.write("open out\nsize\n")
            reader.stdin.flush()
            assert reader.stdout.readline().strip() == "4 Record(s)"
            opened = meta.read_bytes()
        finally:
            reader.kill()
            reader.wait()
    assert reader.returncode == -signal.SIGKILL
    assert opened == meta.read_bytes() == before, "open usunął końcowy NULL"
    rows = subprocess.check_output(["xtrdb", "-n"], cwd=root, text=True, input="open out\nlist 4\nquit\n")
    assert rows.splitlines()[-1] == "{ out_0:null }", rows
    assert meta.read_bytes() == before


def interrupt_engine(root):
    # ROTATION zachowuje istniejący wynik. Hak zatrzymuje silnik po otwarciu magazynów
    # i przed pierwszym zapisem, więc żaden nowy rekord nie może zamaskować ubytku.
    (root / "q.rql").write_text("ROTATION 'counter'\n" + PLAN)
    before = (root / "out.meta").read_bytes()
    cmd = ["xretractor", "q.rql", "-r", "-k", "-f", "-m", "2"]
    env = dict(os.environ, RDB_FAULT_ZERO_STEP_GATE="ready")
    with subprocess.Popen(cmd, cwd=root, env=env) as engine:
        try:
            deadline = time.monotonic() + 10
            while not (root / "ready").exists():
                assert engine.poll() is None and time.monotonic() < deadline, "brak kroku zerowego"
                time.sleep(0.01)
        finally:
            engine.kill()
            engine.wait()
    after = (root / "out.meta").read_bytes()
    # Ponowny start tej samej instancji sprząta jej IPC po SIGKILL i dopisuje kolejny NULL.
    (root / "v.txt").write_text("4\n")
    subprocess.run(cmd, cwd=root, check=True)
    assert engine.returncode == -signal.SIGKILL and after == before, "start silnika zmienił .meta"
    archive, = root.glob("out.meta.old*")
    # Ostatni wpis kończą dwa size_t (licznik i liczba pól) oraz bajt wzorca NULL.
    expected = bytearray(before)
    struct.pack_into("N", expected, -2 * struct.calcsize("N") - 1, 2)
    assert archive.read_bytes() == expected, "wznowienie powinno wydłużyć ostatni segment"


def xtrdb(root, *commands):
    script = "\n".join(["open out", *commands, "quit", ""])
    return subprocess.check_output(["xtrdb", "-n"], cwd=root, text=True, input=script)


def torn_tail(root):
    # Zapis przerwany w połowie wpisu (np. pełny dysk) zostawia w .meta jego początek.
    # Bez usunięcia tej resztki przed dopisaniem indeks się przesuwa i magazyn przestaje się otwierać.
    meta = root / "out.meta"
    intact = meta.read_bytes()
    torn = intact + b"\0\1\0"
    meta.write_bytes(torn)
    result = xtrdb(root, "meta", "list 4")
    assert "total records: 4\n" in result and result.splitlines()[-1] == "{ out_0:null }", result
    assert meta.read_bytes() == torn, "odczyt zmienił plik .meta z niepełną końcówką"

    assert "4 Record(s)" in xtrdb(root, "size", "append"), "append po niepełnej końcówce"
    assert (len(meta.read_bytes()) - 8) % 18 == 0, "dopisanie zostawiło niepełny wpis"
    result = xtrdb(root, "size", "meta", "list 5")
    assert "5 Record(s)" in result and "total records: 5\n" in result, result
    assert result.splitlines()[-2:] == ["{ out_0:null }", "{ out_0:0 }"], result


def torn_tail_engine(root):
    # Ta sama resztka przy wznowieniu zapisu przez silnik; wynik jak dla indeksu bez resztki.
    (root / "q.rql").write_text("ROTATION 'counter'\n" + PLAN)
    (root / "v.txt").write_text("4\n")
    meta = root / "out.meta"
    expected = bytearray(meta.read_bytes())
    expected[:8] = bytes(8)  # przepisany plik dostaje zerowy nagłówek zarezerwowany
    struct.pack_into("N", expected, -2 * struct.calcsize("N") - 1, 2)
    meta.write_bytes(meta.read_bytes() + b"\0\1\0")
    subprocess.run(["xretractor", "q.rql", "-r", "-k", "-f", "-m", "2"], cwd=root, check=True)
    archive, = root.glob("out.meta.old*")
    assert archive.read_bytes() == expected, "wznowienie nie usunęło niepełnej końcówki"


with tempfile.TemporaryDirectory(dir=".") as scratch:
    directory = Path(scratch)
    (directory / "v.txt").write_text("1\n2\n3\n4\n5\n6\n7\n8\n")
    (directory / "q.rql").write_text(PLAN)
    check_index(directory, 3, [3])
    check_index(directory, 8, [3, 1, 4])
    check_index(directory, 4, [3, 1])
    interrupt_reader(directory)
    for scenario in (torn_tail, torn_tail_engine, interrupt_engine):
        with tempfile.TemporaryDirectory(dir=".") as copy:
            shutil.copytree(directory, copy, dirs_exist_ok=True)
            scenario(Path(copy))
