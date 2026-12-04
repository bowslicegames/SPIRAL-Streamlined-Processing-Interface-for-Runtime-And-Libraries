# Spiral OS - build/run container
#
# The image carries everything `make`, `make iso` and `make test` need, plus a
# bootable ISO built from the source in this image.  Default action is to build
# the ISO into /out; `test`, `run` and `shell` are also available (see
# scripts/docker-entrypoint.sh).
#
#   docker build -t spiral-os .
#   docker run --rm -v "$PWD/out:/out" spiral-os
#   docker run --rm -it spiral-os run        # serial console under QEMU
#
# Published as ghcr.io/bowslicegames/spiral-streamlined-processing-interface-for-runtime-and-libraries
# by .github/workflows/docker-image.yml.  The base is the same Ubuntu 24.04 the
# release workflow was verified against, so the container and CI agree on GRUB,
# xorriso and QEMU versions.
FROM ubuntu:24.04

ARG DEBIAN_FRONTEND=noninteractive

# build-essential + python3: kernel, user programs, initrd and roots.c.
# grub-pc-bin/grub-efi-amd64-bin/grub-common/xorriso/mtools: hybrid ISO.
# qemu-system-x86/ovmf: `test`, `run` and the ISO boot test.
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
        build-essential \
        ca-certificates \
        file \
        python3 \
        grub-pc-bin \
        grub-efi-amd64-bin \
        grub-common \
        xorriso \
        mtools \
        qemu-system-x86 \
        ovmf \
 && rm -rf /var/lib/apt/lists/*

WORKDIR /spiral
COPY . .

# Build once at image time so `docker run` has an ISO immediately.  `make test`
# is deliberately not run here: it needs a KVM host or QEMU, which belongs on
# the machine that runs the container.
RUN make -j"$(nproc)" iso \
 && cp -f build/spiral.iso spiral-os.iso \
 && test -s spiral-os.iso

# Host directory where a freshly built ISO is left.
VOLUME ["/out"]

ENTRYPOINT ["/spiral/scripts/docker-entrypoint.sh"]
CMD ["build"]
