# syntax=docker/dockerfile:1
# Obraz przebiegow ewaluacji #665 (etap C): migawka zadania bez plikow
# instrukcji, zbudowany i zainstalowany build/Debug oraz katalog all-off w
# build/Release-Ablation/ - wspolne dla wszystkich warunkow. Kroki budowy jak
# job `commit` w scripts/test-ci.sh. Budowa: scripts/agent-eval/build-image.sh.
FROM micwide/buildenv-retractordb:latest

USER root
COPY --from=claudebin claude /usr/local/bin/claude
RUN chmod 755 /usr/local/bin/claude

USER developer
ENV PATH=/home/developer/.local/bin:$PATH
WORKDIR /home/developer/retractordb
COPY --chown=developer:developer . .

RUN bash -ec '. "$HOME/.venv/bin/activate" 2>/dev/null || true; \
    scripts/buildrdb.sh toolchain conan < /dev/null; \
    scripts/buildrdb.sh validate; \
    scripts/buildrdb.sh ninja; \
    conan source .; \
    conan install . -s build_type=Debug --build missing; \
    conan build . -s build_type=Debug --build missing; \
    (cd build/Debug && ninja install)'

ARG ALLOFF=dedup-OFF_share-OFF_comm-OFF_factor-OFF_probe-OFF_simplify-OFF
RUN bash -ec '. "$HOME/.venv/bin/activate" 2>/dev/null || true; \
    conan install . -s build_type=Release --build missing; \
    cmake -S . -B build/Release-Ablation/$ALLOFF -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_TOOLCHAIN_FILE=$PWD/build/Release/generators/conan_toolchain.cmake \
      -DRDB_OPT_DEDUP_SUBSTRATES=OFF -DRDB_OPT_SHARE_EQUIVALENT_SELECTS=OFF \
      -DRDB_OPT_COMMUTATIVE_ADD=OFF -DRDB_OPT_FACTOR_MATCHED_HASH_TIMEMOVES=OFF \
      -DRDB_OPT_SIMPLIFY_EXPRESSIONS=OFF -DRDB_BENCH_PROBE=OFF; \
    cmake --build build/Release-Ablation/$ALLOFF'

# Srodowisko jak u czlowieka i w CI (activate_venv w scripts/test-ci.sh): PyYAML,
# cmake-format i reszta narzedzi z ~/.venv bez jawnej aktywacji.
ENV VIRTUAL_ENV=/home/developer/.venv
ENV PATH=/home/developer/.venv/bin:$PATH
