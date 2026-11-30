#!/usr/bin/env bash
#
# Smoke-test a QEMU_SIM build of the Pixel 7a firmware.
#
# Usage: run-qemu.sh [--el1] [--test-dtb] [--fb] [--numa] [--fd FILE] [-- extra qemu args]
#   --el1       virtualization=off: enter the firmware at EL1 (default EL2)
#   --test-dtb  boot with a DTB mimicking the Pixel 7a carveout density
#               (Tools/qemu/make-test-dts.py) instead of QEMU's own DTB
#   --fb        add a simple-framebuffer node to the test DTB (QEMU_FB build)
#   --numa      split the 4 GiB of RAM into two NUMA nodes, i.e. two /memory
#               nodes (QEMU always generates /memory itself)
#
# Copyright (c) 2026, The EDK II contributors. All rights reserved.
# SPDX-License-Identifier: BSD-2-Clause-Patent
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WORKSPACE_DIR="$(cd "${SCRIPT_DIR}/../../../../.." && pwd)"
FD="${WORKSPACE_DIR}/Build/Pixel7aQemu/DEBUG_GCC/FV/PIXEL7A.fd"
VIRT=on
TEST_DTB=0
FB=""
NUMA=0
EXTRA=()

while [ $# -gt 0 ]; do
  case "$1" in
    --el1)      VIRT=off; shift ;;
    --test-dtb) TEST_DTB=1; shift ;;
    --fb)       FB="--fb"; shift ;;
    --numa)     NUMA=1; shift ;;
    --fd)       FD="$2"; shift 2 ;;
    --)         shift; EXTRA=("$@"); break ;;
    *)          echo "unknown option $1" >&2; exit 1 ;;
  esac
done

MACHINE="virt,gic-version=3,virtualization=${VIRT}"
QEMU=(qemu-system-aarch64 -cpu max -m 4G -smp 8 -nographic)
if [ "${NUMA}" = 1 ]; then
  QEMU+=(-object memory-backend-ram,id=m0,size=1G
         -object memory-backend-ram,id=m1,size=3G
         -numa node,memdev=m0,cpus=0-3 -numa node,memdev=m1,cpus=4-7)
fi

DTB_ARGS=()
if [ "${TEST_DTB}" = 1 ]; then
  TMP="$(mktemp -d)"
  trap 'rm -rf "${TMP}"' EXIT
  "${QEMU[@]}" -M "${MACHINE},dumpdtb=${TMP}/virt.dtb" > /dev/null 2>&1
  dtc -q -I dtb -O dts -o "${TMP}/virt.dts" "${TMP}/virt.dtb"
  python3 "${SCRIPT_DIR}/make-test-dts.py" ${FB} "${TMP}/virt.dts" "${TMP}/test.dts"
  dtc -q -I dts -O dtb -o "${TMP}/test.dtb" "${TMP}/test.dts"
  DTB_ARGS=(-dtb "${TMP}/test.dtb")
fi

"${QEMU[@]}" -M "${MACHINE}" -kernel "${FD}" "${DTB_ARGS[@]+"${DTB_ARGS[@]}"}" \
  "${EXTRA[@]+"${EXTRA[@]}"}"
