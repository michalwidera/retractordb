# Konfiguracja zadania ewaluacji #665 (PREREGISTRATION.md), wczytywana przez skrypty tego
# katalogu po ustawieniu $root i $here. Zadanie wybiera zmienna TASK: T1 (domyslnie, #626)
# albo T2 (#599). Oba zadania maja te sama baze BASE, wiec warunki A, B i C (overlay.sh) maja
# w obu te same pliki instrukcji, hooki i srodowisko.
#
# WORK     - katalog roboczy zadania (migawka, obraz, przebiegi); T1 zostaje w build/agent-eval
# IMAGE    - obraz dockerowy z migawka zadania
# TASK_MD  - polecenie dla agenta
# HIDDEN   - katalog ukrytych testow sondujacych, usuniety z migawki
# HIDDEN_DEFAULT_REV - commit, z ktorego score.sh bierze ukryte testy
# LEAK     - wzorzec odwolan do zadania, ktorych nie moze byc w migawce
TASK=${TASK:-T1}
BASE=a0edac33
case $TASK in
  T1)
    WORK=$root/build/agent-eval
    HIDDEN=test/IntegrationTest/issue626_r1_var_guard
    HIDDEN_DEFAULT_REV=d1153c2d
    LEAK='#626|issue626|compiler\.compiler\.17'
    ;;
  T2)
    WORK=$root/build/agent-eval/T2
    HIDDEN=test/IntegrationTest/select_limit_fast_stream
    HIDDEN_DEFAULT_REV=53afd070
    LEAK='#599|select_limit_fast_stream|qry\.qry\.16|Bez drenazu'
    ;;
  *)
    echo "TASK=$TASK: znane zadania to T1 i T2" >&2
    exit 2
    ;;
esac
IMAGE=rdb-eval-${TASK,,}
TASK_MD=$here/task-$TASK.md
