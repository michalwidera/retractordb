FROM debian:trixie-slim

ENV DEBIAN_FRONTEND=noninteractive
ENV PATH=/opt/retractordb-venv/bin:$PATH

# libpython3.13: wspoldzielona biblioteka interpretera, ktora PyInstaller wkleja do binarki
# rql2svg (tools/rql2svg, D46); Debian trzyma ja poza pakietem python3.
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential g++ git ninja-build python3 python3-venv libpython3.13 valgrind \
    pkg-config ca-certificates curl file \
    && rm -rf /var/lib/apt/lists/*

COPY tools/rql2svg/requirements-build.txt /tmp/rql2svg-requirements-build.txt
RUN python3 -m venv /opt/retractordb-venv \
    && pip install --no-cache-dir conan 'cmake>=4.4.2' \
    && pip install --no-cache-dir -r /tmp/rql2svg-requirements-build.txt

WORKDIR /tmp/retractordb
