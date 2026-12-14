# rql2svg: rysunek planu zapytania RQL jako SVG (README.md w tym katalogu).
#
# Narzedzie w Pythonie (biblioteka standardowa), instalowane razem z xretractor w komponencie
# `portable`: `ninja install`, paczka przenosna i .deb. Launcher bin/rql2svg szuka modulow w
# ../share/retractordb/rql2svg wzgledem wlasnej rzeczywistej sciezki i bierze xretractor z tego
# samego katalogu bin, wiec obie sciezki musza zostac sasiadami w jednym prefiksie.
# Testy rejestruje test/Rql2svgTest.

set(RQL2SVG_MODULES
    drawio_lib.py
    graph.py
    layout.py
    plan.py
    render.py
    rql2svg.py
    source.py
    state.py)

install(
  PROGRAMS bin/rql2svg
  DESTINATION ${CMAKE_INSTALL_BINDIR}
  COMPONENT portable)
install(
  FILES ${RQL2SVG_MODULES}
  DESTINATION share/retractordb/rql2svg
  COMPONENT portable)
install(
  FILES README.md
  DESTINATION share/doc/retractordb/rql2svg
  COMPONENT portable)
