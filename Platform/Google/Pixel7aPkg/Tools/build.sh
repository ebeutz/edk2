#!/usr/bin/env bash
#
# Build the Google Pixel 7a UEFI firmware.
#
# Usage: Tools/build.sh [-b DEBUG|RELEASE|NOOPT] [-D NAME=VALUE ...] [extra build args]
#   e.g. Tools/build.sh -b RELEASE
#        Tools/build.sh -D QEMU_SIM=TRUE
#        Tools/build.sh -D DEBUG_OUTPUT=UART
#
# Output: Build/Pixel7a/<TARGET>_GCC/FV/PIXEL7A.fd
#         (Build/Pixel7aQemu/... with -D QEMU_SIM=TRUE)
#
# Copyright (c) 2026, The EDK II contributors. All rights reserved.
# SPDX-License-Identifier: BSD-2-Clause-Patent
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WORKSPACE_DIR="$(cd "${SCRIPT_DIR}/../../../.." && pwd)"

TARGET=DEBUG
ARGS=()
while [ $# -gt 0 ]; do
  case "$1" in
    -b) TARGET="$2"; shift 2 ;;
    *)  ARGS+=("$1"); shift ;;
  esac
done

export GCC_AARCH64_PREFIX="${GCC_AARCH64_PREFIX:-aarch64-linux-gnu-}"

cd "${WORKSPACE_DIR}"
# edksetup.sh does not cope with "set -u"
set +u
# shellcheck disable=SC1091
source edksetup.sh > /dev/null
set -u

if [ ! -x BaseTools/Source/C/bin/GenFw ] && [ ! -x BaseTools/BinWrappers/PosixLike/GenFw ]; then
  make -C BaseTools -j"$(nproc)"
fi

build -a AARCH64 -t GCC -b "${TARGET}" \
  -p Platform/Google/Pixel7aPkg/Pixel7a.dsc \
  -n "$(nproc)" "${ARGS[@]+"${ARGS[@]}"}"

OUT=Pixel7a
for A in "${ARGS[@]+"${ARGS[@]}"}"; do
  [ "${A}" = "QEMU_SIM=TRUE" ] && OUT=Pixel7aQemu
done
echo "FD: ${WORKSPACE_DIR}/Build/${OUT}/${TARGET}_GCC/FV/PIXEL7A.fd"
