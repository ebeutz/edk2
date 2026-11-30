#!/usr/bin/env bash
#
# Wrap the Pixel 7a firmware (PIXEL7A.fd, an arm64 "Image") into an Android
# boot image that the stock boot loader can start with "fastboot boot".
#
# Usage: Tools/mkbootimg.sh [options]
#   -f, --fd FILE            firmware image (default: Build/Pixel7a/DEBUG_GCC/FV/PIXEL7A.fd)
#   -o, --output FILE        boot image to write (default: <fd dir>/boot.img)
#   --header-version 4|2     boot image header version (default: 4, as used by lynx)
#   --compress lz4|none      kernel compression (default: lz4 = LEGACY lz4 frame,
#                            "lz4 -l -12", which is what the Pixel 7a/7 ABL accepts;
#                            a modern lz4 frame makes "fastboot boot" fall back to
#                            the boot loader)
#   --dtb FILE               DTB to embed (header v2 only, required there)
#   --ramdisk FILE           ramdisk (default: none; an empty one for v2)
#   --cmdline STRING         kernel command line (default: empty)
#   --os-version X.Y.Z       (default: 16.0.0)
#   --os-patch-level YYYY-MM (default: 2026-01)
#
# Header v4 (default): kernel only, page size 4096, no DTB (lynx takes its DTB
# from vendor_kernel_boot + dtbo, which stay flashed).
# Header v2: kernel + (empty) ramdisk + DTB, page size 4096, base 0x80000000.
#
# Copyright (c) 2026, The EDK II contributors. All rights reserved.
# SPDX-License-Identifier: BSD-2-Clause-Patent
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WORKSPACE_DIR="$(cd "${SCRIPT_DIR}/../../../.." && pwd)"

FD="${WORKSPACE_DIR}/Build/Pixel7a/DEBUG_GCC/FV/PIXEL7A.fd"
OUT=""
HDR=4
COMPRESS=lz4
DTB=""
RAMDISK=""
CMDLINE=""
OS_VERSION="16.0.0"
OS_PATCH_LEVEL="2026-01"

die() { echo "mkbootimg.sh: $*" >&2; exit 1; }

while [ $# -gt 0 ]; do
  case "$1" in
    -f|--fd)            FD="$2"; shift 2 ;;
    -o|--output)        OUT="$2"; shift 2 ;;
    --header-version)   HDR="$2"; shift 2 ;;
    --compress)         COMPRESS="$2"; shift 2 ;;
    --dtb)              DTB="$2"; shift 2 ;;
    --ramdisk)          RAMDISK="$2"; shift 2 ;;
    --cmdline)          CMDLINE="$2"; shift 2 ;;
    --os-version)       OS_VERSION="$2"; shift 2 ;;
    --os-patch-level)   OS_PATCH_LEVEL="$2"; shift 2 ;;
    -h|--help)          sed -n '2,/^set -euo/p' "$0" | sed '$d'; exit 0 ;;
    *)                  die "unknown option $1" ;;
  esac
done

[ -f "${FD}" ] || die "firmware image ${FD} not found (run Tools/build.sh first)"
[ -n "${OUT}" ] || OUT="$(dirname "${FD}")/boot.img"
case "${HDR}" in 2|4) ;; *) die "--header-version must be 4 or 2" ;; esac

# Sanity check: arm64 Image magic at offset 0x38.
MAGIC="$(dd if="${FD}" bs=1 skip=56 count=4 2>/dev/null)"
[ "${MAGIC}" = "ARMd" ] || die "${FD} does not carry an arm64 Image header"

TMP="$(mktemp -d)"
trap 'rm -rf "${TMP}"' EXIT

case "${COMPRESS}" in
  lz4)
    if ! command -v lz4 > /dev/null; then
      if command -v apt-get > /dev/null; then
        echo "lz4 not found, installing it with apt-get" >&2
        (apt-get install -y lz4 || sudo apt-get install -y lz4) > /dev/null
      fi
      command -v lz4 > /dev/null || die "lz4 is required (or use --compress none)"
    fi
    lz4 -q -f -l -12 "${FD}" "${TMP}/kernel"
    # Legacy lz4 frame magic 0x184C2102 (bytes 02 21 4C 18).
    [ "$(od -An -tx1 -N4 "${TMP}/kernel" | tr -d ' \n')" = "02214c18" ] \
      || die "lz4 did not produce a legacy frame"
    ;;
  none)
    cp "${FD}" "${TMP}/kernel"
    ;;
  *)
    die "--compress must be lz4 or none"
    ;;
esac

#
# Some distribution packages of mkbootimg import a "gki" module that is only
# needed for GKI certificate signing and is not shipped. Provide a stub.
#
MKBOOTIMG=(mkbootimg)
command -v mkbootimg > /dev/null || die "mkbootimg not found"
if ! mkbootimg --help > /dev/null 2>&1; then
  mkdir -p "${TMP}/py/gki"
  : > "${TMP}/py/gki/__init__.py"
  cat > "${TMP}/py/gki/generate_gki_certificate.py" <<'PYEOF'
def generate_gki_certificate(*args, **kwargs):
    raise RuntimeError("GKI signing is not supported by this wrapper")
PYEOF
  export PYTHONPATH="${TMP}/py${PYTHONPATH:+:${PYTHONPATH}}"
  mkbootimg --help > /dev/null 2>&1 || die "mkbootimg does not run"
fi

ARGS=(--header_version "${HDR}" --kernel "${TMP}/kernel"
      --cmdline "${CMDLINE}"
      --os_version "${OS_VERSION}" --os_patch_level "${OS_PATCH_LEVEL}")

if [ "${HDR}" = 2 ]; then
  [ -n "${DTB}" ] || die "header version 2 needs --dtb"
  if [ -z "${RAMDISK}" ]; then
    RAMDISK="${TMP}/ramdisk"
    : > "${RAMDISK}"
  fi
  ARGS+=(--pagesize 4096 --base 0x80000000 --kernel_offset 0x00008000
         --ramdisk_offset 0x01000000 --tags_offset 0x00000100
         --dtb "${DTB}" --dtb_offset 0x01f00000 --ramdisk "${RAMDISK}")
else
  [ -z "${DTB}" ] || die "--dtb is not used with header version 4"
  if [ -n "${RAMDISK}" ]; then
    ARGS+=(--ramdisk "${RAMDISK}")
  fi
fi

"${MKBOOTIMG[@]}" "${ARGS[@]}" -o "${OUT}"

echo "boot image: ${OUT} (header v${HDR}, kernel: ${COMPRESS})"
echo "start it with:  fastboot boot ${OUT}"
