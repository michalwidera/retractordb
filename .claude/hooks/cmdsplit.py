# Rozbior polecenia Bash na proste polecenia - wspolny dla git-guard.py i one-build-guard.py (#665).
# Separatory &&, ||, ;, |, &, nowa linia i nawiasy dziela polecenie; cytaty zostaja w jednym slowie.
# Przypisania zmiennych przed poleceniem (FOO=1 cmd) sa zdejmowane. Zagniezdzen (bash -c, $(...)) nie rozbiera.
import shlex

SEPARATORS = {"&&", "||", ";", "|", "\n", "&", "(", ")"}


def simple_commands(cmd: str) -> list[list[str]]:
    """Lista prostych polecen (slowa); ValueError przy niedomknietym cytacie."""
    lx = shlex.shlex(cmd, posix=True, punctuation_chars="();<>|&\n")
    lx.whitespace = " \t\r"
    lx.whitespace_split = True
    out, cur = [], []
    for t in list(lx) + ["\n"]:
        if t in SEPARATORS:
            i = 0
            while i < len(cur) and "=" in cur[i] and not cur[i].startswith("-"):
                i += 1
            if cur[i:]:
                out.append(cur[i:])
            cur = []
        else:
            cur.append(t)
    return out
