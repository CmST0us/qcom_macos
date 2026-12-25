# syntax=docker/dockerfile:1.7
# Multi-stage hermetic build environment for qcom_macos (Radxa Dragon Q8B / SC8280XP)
# Targets:
#   sdk-lite : UEFI apps, ADT, trustcache, VerifiedRoot, udif userdata-root.img,
#              512 MiB FAT32 esp.img, GPT + EDL/Fastboot bundles, QEMU AAVMF, TLC, edl-ng
#   full-xnu : Adds open-source Linux XNU Mach-O cross-toolchain via UniXNU setup-toolchain.py

FROM ubuntu:24.04 AS sdk-lite
ARG TARGETARCH
ARG TLA_URL="https://github.com/tlaplus/tlaplus/releases/latest/download/tla2tools.jar"
ARG EDL_NG_URL="https://github.com/strongtz/edl-ng/releases/download/v1.6.0/edl-ng-dist-v1.6.0.zip"
ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    clang \
    lld \
    llvm \
    device-tree-compiler \
    mtools \
    dosfstools \
    gdisk \
    qemu-system-arm \
    qemu-efi-aarch64 \
    openjdk-17-jre-headless \
    python3 \
    python3-venv \
    git \
    curl \
    ca-certificates \
    unzip \
    xz-utils \
    usbutils \
    android-tools-fastboot \
    cmake \
    ninja-build \
    unifdef \
    bison \
    flex \
    patch \
    rsync \
    tcsh \
    pkg-config \
    libssl-dev \
    zlib1g-dev \
    libbsd-dev \
    uuid-dev \
    libusb-1.0-0 \
    file \
    make \
 && rm -rf /var/lib/apt/lists/*

# Install TLC (tla2tools.jar) from optional docker/vendor/ or download
COPY docker/vendor/ /tmp/vendor/
RUN mkdir -p /opt/tla && \
    if [ -f /tmp/vendor/tla2tools.jar ]; then \
      cp /tmp/vendor/tla2tools.jar /opt/tla/tla2tools.jar; \
    else \
      curl -fsSL "$TLA_URL" -o /opt/tla/tla2tools.jar; \
    fi

# Install edl-ng matching container TARGETARCH (arm64 / amd64)
RUN set -eu; \
    case "${TARGETARCH:-arm64}" in \
      arm64) ARCH_DIR="edl-ng-linux-arm64" ;; \
      amd64) ARCH_DIR="edl-ng-linux-x64" ;; \
      *) echo "Unsupported TARGETARCH=${TARGETARCH}" >&2; exit 1 ;; \
    esac; \
    ZIP_PATH=""; \
    for z in /tmp/vendor/edl-ng-dist-*.zip; do \
      if [ -f "$z" ]; then ZIP_PATH="$z"; break; fi; \
    done; \
    if [ -z "$ZIP_PATH" ]; then \
      ZIP_PATH="/tmp/edl-ng-dist.zip"; \
      curl -fsSL "$EDL_NG_URL" -o "$ZIP_PATH"; \
    fi; \
    unzip -p "$ZIP_PATH" "${ARCH_DIR}/edl-ng" > /usr/local/bin/edl-ng; \
    chmod 0755 /usr/local/bin/edl-ng; \
    rm -rf /tmp/vendor /tmp/edl-ng-dist.zip

COPY docker/entrypoint.sh /usr/local/bin/q8b-entrypoint
RUN chmod 0755 /usr/local/bin/q8b-entrypoint

ENV TLA2TOOLS_JAR=/opt/tla/tla2tools.jar \
    QEMU_EDK2_CODE=/usr/share/AAVMF/AAVMF_CODE.fd \
    Q8B_BACKEND=host

WORKDIR /workspace
ENTRYPOINT ["/usr/local/bin/q8b-entrypoint"]
CMD ["bash"]

FROM sdk-lite AS full-xnu
ARG JOBS=4
COPY third_party/UniXNU/scripts/linux /tmp/unixnu-linux
RUN python3 /tmp/unixnu-linux/setup-toolchain.py --package-manager apt -j "${JOBS}" /opt/unixnu-linux \
 && rm -rf /tmp/unixnu-linux
ENV UNIXNU_TOOLCHAIN=/opt/unixnu-linux
