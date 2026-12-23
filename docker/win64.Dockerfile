# SPDX-License-Identifier: MIT
# Windows (x86_64) cross-build of qemu-system-arm.exe with the thd74 machine, the way QEMU's
# own CI builds for Windows (Fedora with the MinGW-w64 packages):
#   docker build -f docker/win64.Dockerfile -t thd74-emu-win64 .
#   docker run --rm -v "$PWD/out:/out" thd74-emu-win64 sh docker/win64-bundle.sh /out
# The result needs the MinGW-w64 runtime DLLs next to it; docker/win64-bundle.sh copies
# qemu-system-arm.exe and exactly the DLLs it imports into one folder. The installer:
#   docker run --rm -v "$PWD/out:/out" thd74-emu-win64 sh docker/win64-installer.sh /out/win64
# (mingw32-nsis provides makensis; rpm, which every Fedora image has, names each DLL's package and
# licence for THIRD_PARTY/).
# Base image pinned by digest (fedora:42).
FROM fedora:42@sha256:99e203b80b1c3d8f7e161ec10a68fd02b081ef83a3963553e513c82846b97814
# gcc (native) is for the host-side code generators QEMU's meson files declare
RUN dnf -y install --setopt=install_weak_deps=False \
        git make patch xz tar gzip diffutils findutils python3 ninja-build bison flex gcc \
        mingw64-gcc mingw64-glib2 mingw64-pixman mingw64-zlib mingw64-pkg-config \
        mingw64-winpthreads-static mingw32-nsis unzip curl \
    && dnf clean all
WORKDIR /src
COPY . /src
ARG QEMU_FROM=
ARG JOBS=
RUN make win64 QEMU_FROM="$QEMU_FROM" JOBS="$JOBS"
