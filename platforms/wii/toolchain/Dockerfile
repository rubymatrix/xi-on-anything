# The Wii port's toolchain as platforms/wii/toolchain/wii.lock.json pins it:
# Ubuntu 26.04 by digest, its packages at the lock's versions from Ubuntu's
# snapshot, and devkitPPC r50 (GCC 16.1.0) with libogc 3.1.0, installed by
# tools/setup_wii_toolchain.py, which checks every file against the lock.
#
#   docker build -t xi-wii -f platforms/wii/toolchain/Dockerfile .
#   docker run --rm --user "$(id -u):$(id -g)" -v "$PWD":/src xi-wii \
#       python3 tools/build_wii.py toolchain-check
#   docker run --rm --user "$(id -u):$(id -g)" -v "$PWD":/src xi-wii \
#       python3 tools/build_wii.py plat-test
#
# The game's DOL (build_wii.py host) is built from your own FINAL FANTASY XI:
# generated/ must be in the mounted checkout. It is never in the image. Where
# generated is a symlink, mount the folder it names at the same path too, so
# the link resolves in the container:
#   docker run --rm --user "$(id -u):$(id -g)" -v "$PWD":/src \
#       -v "$(readlink -f generated)":"$(readlink -f generated)" \
#       xi-wii python3 tools/build_wii.py host
# The build context is the checkout. Dockerfile.dockerignore lets only the
# lock and two tools into it.
FROM ubuntu:26.04@sha256:d66b366dac61b575bee2aef07e9c26e8070096fbe84a3d4d3eb0da069b5d76db
ENV DEBIAN_FRONTEND=noninteractive
# The lock's apt snapshot and groups: wii (python3, git, cc, pefile,
# capstone) and be (qemu-ppc, the powerpc-linux-gnu GCC).
ARG APT_SNAPSHOT=20261122T000000Z
ARG APT_GROUPS=wii,be
# apt reaches the snapshot over HTTPS, so ca-certificates comes first from
# the live archive. The lock's version replaces it.
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates \
 && apt-get update --snapshot ${APT_SNAPSHOT} \
 && apt-get install -y --no-install-recommends python3 \
 && rm -rf /var/lib/apt/lists/*
COPY platforms/wii/toolchain/wii.lock.json platforms/wii/toolchain/devkitpro-wii.x86_64.files platforms/wii/toolchain/devkitpro-wii.aarch64.files /opt/xi-toolchain/platforms/wii/toolchain/
COPY tools/wii_lock.py tools/setup_wii_toolchain.py /opt/xi-toolchain/tools/
RUN python3 /opt/xi-toolchain/tools/setup_wii_toolchain.py --prefix /opt/devkitpro-wii --cache /tmp/xi-cache \
        --apt --apt-exact --apt-groups ${APT_GROUPS} \
 && rm -rf /tmp/xi-cache /var/lib/apt/lists/* \
 && git config --system --add safe.directory '*'
ENV DEVKITPRO=/opt/devkitpro-wii
ENV DEVKITPPC=/opt/devkitpro-wii/devkitPPC
# Runs write build/wii and the tools' caches into the mounted checkout.
ENV HOME=/tmp
WORKDIR /src
