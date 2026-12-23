# SPDX-License-Identifier: MIT
# Linux build of the TH-D74 emulator from a clean checkout:
#   docker build -f docker/linux.Dockerfile -t thd74-emu .
#   docker run --rm thd74-emu emu/build/c6x/dsprun 2>&1 | head -3
# The image holds qemu-system-arm with the thd74 machine (qemu-machine/qemu-src/build/) and the
# DSP tools (emu/build/c6x/). Nothing from Kenwood or TI is in it. To also run the DSP tests,
# mount your own TI C6000 code generation tools:
#   docker run --rm -v /opt/ti-cgt-c6000_8.5.0.LTS:/cgt:ro -e CGT=/cgt thd74-emu make test
# Base image pinned by digest (debian:bookworm-slim, amd64 + arm64 index).
FROM debian:bookworm-slim@sha256:8fc23199a66929a35c183c2592c022cd5a99f07fd512fc0e1b9cee4b7329fe2c
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl git make patch xz-utils build-essential python3 python3-venv \
        ninja-build pkg-config flex bison libglib2.0-dev libpixman-1-dev libfdt-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . /src
# QEMU v11.1.1 by git tag, checked against the pinned commit (QEMU_FROM=download uses the
# release tarball and its pinned SHA-256 instead)
ARG QEMU_FROM=
ARG JOBS=
RUN make build QEMU_FROM="$QEMU_FROM" JOBS="$JOBS" && make test
