#!/usr/bin/env python3
#
# Turn the DTS of a QEMU "virt" machine (-m 4G) into a test DTS that mimics
# the Pixel 7a boot loader DTB: a dense set of /reserved-memory carveouts
# (no-map, mapped, reusable, dynamic, unaligned, overlapping, multi-tuple,
# disabled) in the first 2 GiB, one in the upper part of RAM, a /memreserve/
# entry and, optionally, a simple-framebuffer node.
#
# Note: QEMU always rewrites the /memory nodes of a -dtb from -m / -numa, so
# multiple DRAM banks are produced with -numa (see run-qemu.sh --numa), and
# a hole between banks cannot be emulated.
#
# Copyright (c) 2026, The EDK II contributors. All rights reserved.
# SPDX-License-Identifier: BSD-2-Clause-Patent
#
import argparse
import re
import sys

RESERVED = """\
\treserved-memory {
\t\t#address-cells = <0x02>;
\t\t#size-cells = <0x02>;
\t\tranges;

\t\t/* like sec_dram: secure carveout, never map */
\t\tsec_dram@50000000 {
\t\t\treg = <0x00 0x50000000 0x00 0x08e00000>;
\t\t\tno-map;
\t\t};

\t\t/* like a modem carveout, adjacent to sec_dram */
\t\tmodem@58e00000 {
\t\t\treg = <0x00 0x58e00000 0x00 0x02000000>;
\t\t\tno-map;
\t\t};

\t\t/* like abl: reserved but mappable */
\t\tabl@60000000 {
\t\t\treg = <0x00 0x60000000 0x00 0x01000000>;
\t\t};

\t\t/* CMA pool: reusable */
\t\tcma@64000000 {
\t\t\tcompatible = "shared-dma-pool";
\t\t\treg = <0x00 0x64000000 0x00 0x04000000>;
\t\t\treusable;
\t\t};

\t\t/* like sec_pt: secure page tables, never map */
\t\tsec_pt@70000000 {
\t\t\treg = <0x00 0x70000000 0x00 0x03800000>;
\t\t\tno-map;
\t\t};

\t\t/* two tuples in one node, one of them overlapping the next node */
\t\tmulti@80000000 {
\t\t\treg = <0x00 0x80000000 0x00 0x00100000 0x00 0x80800000 0x00 0x00200000>;
\t\t\tno-map;
\t\t};
\t\toverlap@80900000 {
\t\t\treg = <0x00 0x80900000 0x00 0x00400000>;
\t\t};

\t\t/* tiny, not page aligned */
\t\tseclog@b7200800 {
\t\t\treg = <0x00 0xb7200800 0x00 0x00000800>;
\t\t\tno-map;
\t\t};

\t\t/* like ramoops */
\t\tramoops@bd3ff000 {
\t\t\tcompatible = "ramoops";
\t\t\treg = <0x00 0xbd3ff000 0x00 0x00400000>;
\t\t};

\t\t/* dynamically placed pool: nothing for firmware to do */
\t\tvframe {
\t\t\tcompatible = "shared-dma-pool";
\t\t\tsize = <0x00 0x20000000>;
\t\t\treusable;
\t\t};

\t\t/* no-map in the high bank */
\t\thigh@120000000 {
\t\t\treg = <0x01 0x20000000 0x00 0x00100000>;
\t\t\tno-map;
\t\t};

\t\t/* status = disabled is still honoured (conservative) */
\t\tdisabled@a0000000 {
\t\t\treg = <0x00 0xa0000000 0x00 0x00100000>;
\t\t\tno-map;
\t\t\tstatus = "disabled";
\t\t};
\t};
"""

FB = """\
\t\tframebuffer@7c000000 {
\t\t\tcompatible = "simple-framebuffer";
\t\t\treg = <0x00 0x7c000000 0x00 0x009e3400>;
\t\t\twidth = <1080>;
\t\t\theight = <2400>;
\t\t\tstride = <4320>;
\t\t\tformat = "a8r8g8b8";
\t\t\tstatus = "okay";
\t\t};
"""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("input")
    parser.add_argument("output")
    parser.add_argument("--fb", action="store_true",
                        help="add a simple-framebuffer node under /chosen")
    args = parser.parse_args()

    dts = open(args.input).read()
    dts, count = re.subn(r"(\tmemory@40000000 \{.*?\};\n)", lambda m: m.group(1) + "\n" + RESERVED,
                         dts, count=1, flags=re.S)
    if count != 1:
        sys.exit("memory@40000000 node not found")

    dts = dts.replace("/dts-v1/;", "/dts-v1/;\n\n/memreserve/ 0x47000000 0x10000;", 1)

    if args.fb:
        dts, count = re.subn(r"(\tchosen \{\n.*?)(\t\};\n)",
                             lambda m: m.group(1) + FB + m.group(2),
                             dts, count=1, flags=re.S)
        if count != 1:
            sys.exit("chosen node not found")

    open(args.output, "w").write(dts)


if __name__ == "__main__":
    main()
