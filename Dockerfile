# Malix's image is for AArch64.  On a machine of another kind the build is a
# cross build, and the compiler of the host (build/mcc-host) is an AArch64
# binary there, which qemu-user runs: the Makefile runs it through qemu-aarch64
FROM debian:trixie-slim

# git, sqlite3, vim and dash are there for scripts/test_git.py,
# scripts/test_sqlite.py and scripts/test_vim.py, which put Debian's, with
# what each needs, on a disk for Malix, as the toolchain is put there; vim
# brings its runtime, and asks for dash when a command is run from it.
RUN apt-get update && \
    apt-get install -y --no-install-recommends \
        make \
        qemu-system-arm \
        u-boot-qemu \
        gdb-multiarch \
        python3 \
        tar \
        e2fsprogs \
        dosfstools \
        mtools \
        busybox-static \
        curl \
        ca-certificates \
        bzip2 \
        git \
        sqlite3 \
        vim \
        dash && \
    if [ "$(dpkg --print-architecture)" = "arm64" ]; then \
        apt-get install -y --no-install-recommends gcc binutils libc6-dev; \
    else \
        apt-get install -y --no-install-recommends gcc-aarch64-linux-gnu binutils-aarch64-linux-gnu qemu-user; \
    fi && \
    rm -rf /var/lib/apt/lists/*

ENV MALIX_IN_DOCKER=1
WORKDIR /malix

# The sources of the packages that scripts/test_software.py builds on Malix,
# each in a directory of its own: the release tarball from its upstream site
# over HTTPS, checked against the hash the project publishes, or Debian where
# the project publishes none.  dash's own site serves HTTP only, so its
# tarball comes from Debian's archive, and the hash is the one Debian's index
# gives and the project's signed sha512sum beside its release.
#   zlib 1.4      https://zlib.net/         the hash is on the front page
#   lua 5.4.9     https://www.lua.org/ftp/  the hash is in the listing, and Debian's
#   tcc 0.9.27    https://download.savannah.gnu.org/releases/tinycc/
#   dash 0.5.12   https://deb.debian.org/debian/pool/main/d/dash/
RUN mkdir -p /malix-sources/zlib /malix-sources/lua /malix-sources/tcc /malix-sources/dash && \
    curl -fsSL --proto '=https' --proto-redir '=https' \
        -o /malix-sources/zlib/zlib-1.4.tar.gz https://zlib.net/zlib-1.4.tar.gz && \
    echo "02dd159783677a749c04adbdd02b55b8a2bcc7e054f51b76b549199a916ad584  /malix-sources/zlib/zlib-1.4.tar.gz" | sha256sum -c - && \
    curl -fsSL --proto '=https' --proto-redir '=https' \
        -o /malix-sources/lua/lua-5.4.9.tar.gz https://www.lua.org/ftp/lua-5.4.9.tar.gz && \
    echo "2335b6c582a52654f94612bf10d2f4672805d05329aa6568b1d8cd9e5c6fb8e6  /malix-sources/lua/lua-5.4.9.tar.gz" | sha256sum -c - && \
    curl -fsSL --proto '=https' --proto-redir '=https' \
        -o /malix-sources/tcc/tcc-0.9.27.tar.bz2 \
        https://download.savannah.gnu.org/releases/tinycc/tcc-0.9.27.tar.bz2 && \
    echo "de23af78fca90ce32dff2dd45b3432b2334740bb9bb7b05bf60fdbfc396ceb9c  /malix-sources/tcc/tcc-0.9.27.tar.bz2" | sha256sum -c - && \
    curl -fsSL --proto '=https' --proto-redir '=https' \
        -o /malix-sources/dash/dash-0.5.12.tar.gz \
        https://deb.debian.org/debian/pool/main/d/dash/dash_0.5.12.orig.tar.gz && \
    echo "6a474ac46e8b0b32916c4c60df694c82058d3297d8b385b74508030ca4a8f28a  /malix-sources/dash/dash-0.5.12.tar.gz" | sha256sum -c - && \
    echo "13bd262be0089260cbd13530a9cf34690c0abeb2f1920eb5e61be7951b716f9f335b86279d425dbfae56cbd49231a8fdffdff70601a5177da3d543be6fc5eb17  /malix-sources/dash/dash-0.5.12.tar.gz" | sha512sum -c - && \
    echo "the sources are fetched, and their hashes are what their projects and Debian publish"
