#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
import argparse
from pathlib import Path
from struct import iter_unpack

from elftools.elf.elffile import ELFFile


def exports(paths):
    result = {}
    for path in paths:
        for line in path.read_text().splitlines():
            crc, name, *_ = line.split()
            crc = int(crc, 16)
            if name in result and result[name] != crc:
                raise ValueError(f"{path}: conflicting CRC for {name}")
            result[name] = crc
    return result


def versions(elf):
    extended = elf.get_section_by_name("__version_ext_names")
    if extended is not None:
        names = extended.data().rstrip(b"\0").split(b"\0")
        crcs = list(iter_unpack("<I", elf.get_section_by_name("__version_ext_crcs").data()))
        if not crcs and names == [b""]:
            return {}
        return {name.decode(): crc for name, (crc,) in zip(names, crcs, strict=True)}
    basic = elf.get_section_by_name("__versions")
    if basic is None:
        return {}
    return {
        name.split(b"\0", 1)[0].decode(): crc
        for crc, name in iter_unpack("<Q56s", basic.data())
    }


def verify(module, release, symbols, gki_symbols):
    with module.open("rb") as stream:
        elf = ELFFile(stream)
        if elf["e_machine"] != "EM_AARCH64" or not elf.little_endian:
            raise ValueError(f"{module.name}: expected little-endian AArch64")
        info = elf.get_section_by_name(".modinfo").data().split(b"\0")
        vermagic = next(item.decode() for item in info if item.startswith(b"vermagic="))
        # With modversions, Linux compares the ABI flags after the release token.
        flags = vermagic.split()[1:]
        problems = []
        if "modversions" not in flags or "aarch64" not in flags:
            problems.append(f"unexpected {vermagic}")
        if release and vermagic.split()[0] != f"vermagic={release}":
            problems.append(f"unexpected {vermagic}, expected release {release}")

        imports = {
            sym.name for sym in elf.get_section_by_name(".symtab").iter_symbols()
            if sym["st_shndx"] == "SHN_UNDEF" and sym["st_info"]["bind"] == "STB_GLOBAL"
        }
        crcs = versions(elf)
        for name in sorted(imports | crcs.keys()):
            if name not in symbols:
                problems.append(f"undefined symbol {name}")
            elif name not in crcs:
                problems.append(f"missing CRC for {name}")
            elif symbols[name] != crcs[name]:
                problems.append(f"{name}: CRC 0x{crcs[name]:08x}, expected 0x{symbols[name]:08x}")
        return problems, len(crcs), len(crcs.keys() & gki_symbols.keys())


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--release")
    parser.add_argument("--kernel-exports", type=Path, required=True)
    parser.add_argument("--symvers", type=Path, nargs="+", default=[])
    parser.add_argument("--modules", type=Path, required=True)
    args = parser.parse_args()

    gki_symbols = exports([args.kernel_exports])
    symbols = exports([args.kernel_exports, *args.symvers])
    modules = sorted(args.modules.glob("*.ko"))
    if not modules:
        parser.error(f"{args.modules}: no modules found")

    failed = total_crcs = gki_crcs = 0
    for module in modules:
        issues, checked, checked_gki = verify(module, args.release, symbols, gki_symbols)
        total_crcs += checked
        gki_crcs += checked_gki
        failed += bool(issues)
        for issue in issues:
            print(f"{module.name}: {issue}")
    print(f"Modules: {len(modules)}, failed: {failed}, recorded CRCs: {total_crcs}, GKI CRCs: {gki_crcs}")
    return bool(failed)


if __name__ == "__main__":
    raise SystemExit(main())
