"""Odbiorca wyjscia gnuplota wolniejszy od strumienia: ~50 kadrow/s, jak gnuplot z szerokim oknem.

Czyta stdin wiersz po wierszu, zapisuje go do pliku z argumentu i po kazdym poleceniu `plot`
odczekuje 20 ms. Pelny potok zatrzymuje wtedy xqry na zapisie, tak jak robi to prawdziwy gnuplot.
"""

import sys
import time

with open(sys.argv[1], "w", encoding="utf-8") as out:
    for line in sys.stdin:
        out.write(line)
        if line.startswith("plot"):
            time.sleep(0.02)
