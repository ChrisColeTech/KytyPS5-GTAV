#!/usr/bin/env python3
"""Find direct x86-64 references to a guest virtual address in a raw image dump."""

import argparse
from pathlib import Path

import capstone
from capstone.x86 import X86_OP_MEM, X86_REG_RIP


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--image", required=True, type=Path)
    parser.add_argument("--base", required=True, type=lambda value: int(value, 0))
    parser.add_argument("--target", type=lambda value: int(value, 0))
    parser.add_argument("--end", type=lambda value: int(value, 0))
    parser.add_argument("--around", type=lambda value: int(value, 0))
    parser.add_argument("--window", type=lambda value: int(value, 0), default=128)
    args = parser.parse_args()
    if args.target is None and args.around is None:
        parser.error("one of --target or --around is required")

    data = args.image.read_bytes()
    if args.end is not None:
        data = data[: max(0, args.end - args.base)]

    decoder = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    decoder.detail = True
    if args.around is not None:
        start = max(args.base, args.around - args.window)
        stop = min(args.base + len(data), args.around + args.window)
        offset = start - args.base
        for decoded in decoder.disasm(data[offset : stop - args.base], start):
            marker = ">" if decoded.address <= args.around < decoded.address + decoded.size else " "
            raw = " ".join(f"{byte:02x}" for byte in decoded.bytes)
            print(
                f"{marker} 0x{decoded.address:016x} {raw:<44} "
                f"{decoded.mnemonic} {decoded.op_str}"
            )
        return 0
    # Decode only instructions whose first opcode byte can carry a memory operand. The image
    # contains large data regions, so attempting a decode at every byte is prohibitively slow.
    legacy = {0x80, 0x81, 0x83, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x8B, 0x8D,
              0xC6, 0xC7, 0xD8, 0xD9, 0xDA, 0xDB, 0xDC, 0xDD, 0xDE, 0xDF,
              0xF6, 0xF7, 0xFE, 0xFF}
    two_byte = {0x0F}
    vector = {0x62, 0xC4, 0xC5}
    prefixes = {0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65, 0x66, 0x67, 0xF0, 0xF2, 0xF3}
    offset = 0
    while offset < len(data):
        cursor = offset
        while cursor < len(data) and data[cursor] in prefixes:
            cursor += 1
        if cursor < len(data) and 0x40 <= data[cursor] <= 0x4F:
            cursor += 1
        if cursor >= len(data) or data[cursor] not in legacy | two_byte | vector:
            offset += 1
            continue
        decoded = next(decoder.disasm(data[offset : offset + 15], args.base + offset, 1), None)
        if decoded is None:
            offset += 1
            continue
        for index, operand in enumerate(decoded.operands):
            if operand.type != X86_OP_MEM or operand.mem.base != X86_REG_RIP:
                continue
            address = decoded.address + decoded.size + operand.mem.disp
            if address != args.target:
                continue
            access = operand.access
            kinds = []
            if access & capstone.CS_AC_READ:
                kinds.append("read")
            if access & capstone.CS_AC_WRITE:
                kinds.append("write")
            kind = "+".join(kinds) if kinds else f"operand-{index}"
            raw = " ".join(f"{byte:02x}" for byte in decoded.bytes)
            print(
                f"0x{decoded.address:016x} {kind:10} {raw:<44} "
                f"{decoded.mnemonic} {decoded.op_str}"
            )
        offset += 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
