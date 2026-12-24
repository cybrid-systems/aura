#!/usr/bin/env python3
"""Issue #6169: build-time Copy-and-Patch Tier-1 stencil generator.

Each stencil is a tiny LLVM assembly micro-template compiled with the
in-tree clang (LLVM 23) into an object file; the `.text` bytes are extracted
and emitted into src/compiler/tier1_stencils_gen.inc.  The runtime patches
only the declared relocation holes (slot offsets, immediates, helpers and
relative branches) and concatenates the stencils into executable pages.
"""

from __future__ import annotations

import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "src" / "compiler" / "tier1_stencils_gen.inc"

ARM64_TEMPLATES: dict[str, tuple[str, int]] = {
    "prologue": (
        """
        stp x29, x30, [sp, #-48]!
        mov x29, sp
        stp x19, x20, [sp, #16]
        sub sp, sp, #1040
        mov x19, x0
        movz x16, #0
        movk x16, #0, lsl #16
        movk x16, #0, lsl #32
        movk x16, #0, lsl #48
        blr x16
        """,
        40,
    ),
    "epilogue": (
        """
        add sp, sp, #1040
        ldp x19, x20, [sp, #16]
        ldp x29, x30, [sp], #48
        ret
        """,
        16,
    ),
    "const64": (
        """
        movz x9, #0
        movk x9, #0, lsl #16
        movk x9, #0, lsl #32
        movk x9, #0, lsl #48
        str x9, [sp, #0]
        """,
        20,
    ),
    "copy_slot": (
        """
        ldr x9, [sp, #0]
        str x9, [sp, #0]
        """,
        8,
    ),
    "arg_to_slot": (
        """
        ldr x9, [x19, #0]
        str x9, [sp, #0]
        """,
        8,
    ),
    "guard_arg": (
        """
        ldr x9, [x19, #0]
        tst x9, #1
        b.ne .
        """,
        12,
    ),
    "add": (
        """
        ldr x9, [sp, #0]
        ldr x10, [sp, #0]
        adds x12, x9, x10
        b.vs .
        str x12, [sp, #0]
        """,
        20,
    ),
    "sub": (
        """
        ldr x9, [sp, #0]
        ldr x10, [sp, #0]
        subs x12, x9, x10
        b.vs .
        str x12, [sp, #0]
        """,
        20,
    ),
    "mul": (
        """
        ldr x9, [sp, #0]
        ldr x10, [sp, #0]
        asr x13, x9, #1
        mul x12, x13, x10
        smulh x14, x13, x10
        asr x11, x12, #63
        cmp x14, x11
        b.ne .
        str x12, [sp, #0]
        """,
        36,
    ),
    "cmp_eq": (
        """
        ldr x9, [sp, #0]
        ldr x10, [sp, #0]
        cmp x9, x10
        movz x11, #7
        movz x12, #3
        csel x11, x11, x12, eq
        str x11, [sp, #0]
        """,
        28,
    ),
    "cmp_lt": (
        """
        ldr x9, [sp, #0]
        ldr x10, [sp, #0]
        cmp x9, x10
        movz x11, #7
        movz x12, #3
        csel x11, x11, x12, lt
        str x11, [sp, #0]
        """,
        28,
    ),
    "cmp_gt": (
        """
        ldr x9, [sp, #0]
        ldr x10, [sp, #0]
        cmp x9, x10
        movz x11, #7
        movz x12, #3
        csel x11, x11, x12, gt
        str x11, [sp, #0]
        """,
        28,
    ),
    "cmp_le": (
        """
        ldr x9, [sp, #0]
        ldr x10, [sp, #0]
        cmp x9, x10
        movz x11, #7
        movz x12, #3
        csel x11, x11, x12, le
        str x11, [sp, #0]
        """,
        28,
    ),
    "cmp_ge": (
        """
        ldr x9, [sp, #0]
        ldr x10, [sp, #0]
        cmp x9, x10
        movz x11, #7
        movz x12, #3
        csel x11, x11, x12, ge
        str x11, [sp, #0]
        """,
        28,
    ),
    "not_bool": (
        """
        ldr x9, [sp, #0]
        cmp x9, #3
        movz x11, #7
        movz x12, #3
        csel x11, x11, x12, eq
        str x11, [sp, #0]
        """,
        24,
    ),
    "branch": (
        """
        ldr x9, [sp, #0]
        cmp x9, #3
        b.eq .
        b .
        """,
        16,
    ),
    "jump": (
        """
        b .
        """,
        4,
    ),
    "return": (
        """
        ldr x9, [sp, #0]
        mov x0, x9
        b .
        """,
        12,
    ),
    "fallback": (
        """
        movz x16, #0
        movk x16, #0, lsl #16
        movk x16, #0, lsl #32
        movk x16, #0, lsl #48
        blr x16
        movz x0, #0
        b .
        """,
        28,
    ),
    "backedge_tick": (
        """
        ldr x9, [sp, #1024]
        add x9, x9, #1
        str x9, [sp, #1024]
        tst x9, #63
        b.ne .Lskip
        movz x16, #0
        movk x16, #0, lsl #16
        movk x16, #0, lsl #32
        movk x16, #0, lsl #48
        blr x16
        cbnz x0, .
.Lskip:
        """,
        44,
    ),
}

X86_TEMPLATES: dict[str, tuple[str, int]] = {
    "prologue": (
        """
        .byte 0x55
        .byte 0x48, 0x89, 0xe5
        .byte 0x53
        .byte 0x48, 0x81, 0xec, 0x18, 0x04, 0x00, 0x00
        .byte 0x48, 0x89, 0xfb
        .byte 0x48, 0xb8
        .quad 0
        .byte 0xff, 0xd0
        """,
        27,
    ),
    "epilogue": (
        """
        .byte 0x48, 0x81, 0xc4, 0x18, 0x04, 0x00, 0x00
        .byte 0x5b
        .byte 0x5d
        .byte 0xc3
        """,
        10,
    ),
    "const64": (
        """
        .byte 0x48, 0xb8
        .quad 0
        .byte 0x48, 0x89, 0x84, 0x24
        .long 0
        """,
        18,
    ),
    "copy_slot": (
        """
        .byte 0x48, 0x8b, 0x84, 0x24
        .long 0
        .byte 0x48, 0x89, 0x84, 0x24
        .long 0
        """,
        16,
    ),
    "arg_to_slot": (
        """
        .byte 0x48, 0x8b, 0x83
        .long 0
        .byte 0x48, 0x89, 0x84, 0x24
        .long 0
        """,
        15,
    ),
    "guard_arg": (
        """
        .byte 0x48, 0x8b, 0x83
        .long 0
        .byte 0xa8, 0x01
        .byte 0x0f, 0x85
        .long 0
        """,
        15,
    ),
    "add": (
        """
        .byte 0x48, 0x8b, 0x84, 0x24
        .long 0
        .byte 0x48, 0x8b, 0x8c, 0x24
        .long 0
        .byte 0x48, 0x01, 0xc8
        .byte 0x0f, 0x80
        .long 0
        .byte 0x48, 0x89, 0x84, 0x24
        .long 0
        """,
        33,
    ),
    "sub": (
        """
        .byte 0x48, 0x8b, 0x84, 0x24
        .long 0
        .byte 0x48, 0x8b, 0x8c, 0x24
        .long 0
        .byte 0x48, 0x29, 0xc8
        .byte 0x0f, 0x80
        .long 0
        .byte 0x48, 0x89, 0x84, 0x24
        .long 0
        """,
        33,
    ),
    "mul": (
        """
        .byte 0x48, 0x8b, 0x84, 0x24
        .long 0
        .byte 0x48, 0x8b, 0x8c, 0x24
        .long 0
        .byte 0x48, 0xc1, 0xf8, 0x01
        .byte 0x48, 0x0f, 0xaf, 0xc1
        .byte 0x0f, 0x80
        .long 0
        .byte 0x48, 0x89, 0x84, 0x24
        .long 0
        """,
        38,
    ),
    "cmp_eq": (
        """
        .byte 0x48, 0x8b, 0x84, 0x24
        .long 0
        .byte 0x48, 0x8b, 0x8c, 0x24
        .long 0
        .byte 0x48, 0x39, 0xc8
        .byte 0xba, 0x03, 0x00, 0x00, 0x00
        .byte 0x41, 0xb8, 0x07, 0x00, 0x00, 0x00
        .byte 0x44, 0x0f, 0x44, 0xd0
        .byte 0x48, 0x89, 0x94, 0x24
        .long 0
        """,
        42,
    ),
    "cmp_lt": (
        """
        .byte 0x48, 0x8b, 0x84, 0x24
        .long 0
        .byte 0x48, 0x8b, 0x8c, 0x24
        .long 0
        .byte 0x48, 0x39, 0xc8
        .byte 0xba, 0x03, 0x00, 0x00, 0x00
        .byte 0x41, 0xb8, 0x07, 0x00, 0x00, 0x00
        .byte 0x44, 0x0f, 0x4c, 0xd0
        .byte 0x48, 0x89, 0x94, 0x24
        .long 0
        """,
        42,
    ),
    "cmp_gt": (
        """
        .byte 0x48, 0x8b, 0x84, 0x24
        .long 0
        .byte 0x48, 0x8b, 0x8c, 0x24
        .long 0
        .byte 0x48, 0x39, 0xc8
        .byte 0xba, 0x03, 0x00, 0x00, 0x00
        .byte 0x41, 0xb8, 0x07, 0x00, 0x00, 0x00
        .byte 0x44, 0x0f, 0x4f, 0xd0
        .byte 0x48, 0x89, 0x94, 0x24
        .long 0
        """,
        42,
    ),
    "cmp_le": (
        """
        .byte 0x48, 0x8b, 0x84, 0x24
        .long 0
        .byte 0x48, 0x8b, 0x8c, 0x24
        .long 0
        .byte 0x48, 0x39, 0xc8
        .byte 0xba, 0x03, 0x00, 0x00, 0x00
        .byte 0x41, 0xb8, 0x07, 0x00, 0x00, 0x00
        .byte 0x44, 0x0f, 0x4e, 0xd0
        .byte 0x48, 0x89, 0x94, 0x24
        .long 0
        """,
        42,
    ),
    "cmp_ge": (
        """
        .byte 0x48, 0x8b, 0x84, 0x24
        .long 0
        .byte 0x48, 0x8b, 0x8c, 0x24
        .long 0
        .byte 0x48, 0x39, 0xc8
        .byte 0xba, 0x03, 0x00, 0x00, 0x00
        .byte 0x41, 0xb8, 0x07, 0x00, 0x00, 0x00
        .byte 0x44, 0x0f, 0x4d, 0xd0
        .byte 0x48, 0x89, 0x94, 0x24
        .long 0
        """,
        42,
    ),
    "not_bool": (
        """
        .byte 0x48, 0x8b, 0x84, 0x24
        .long 0
        .byte 0x48, 0x83, 0xf8, 0x03
        .byte 0xba, 0x03, 0x00, 0x00, 0x00
        .byte 0x41, 0xb8, 0x07, 0x00, 0x00, 0x00
        .byte 0x44, 0x0f, 0x44, 0xd0
        .byte 0x48, 0x89, 0x94, 0x24
        .long 0
        """,
        35,
    ),
    "branch": (
        """
        .byte 0x48, 0x8b, 0x84, 0x24
        .long 0
        .byte 0x48, 0x83, 0xf8, 0x03
        .byte 0x0f, 0x84
        .long 0
        .byte 0xe9
        .long 0
        """,
        23,
    ),
    "jump": (
        """
        .byte 0xe9
        .long 0
        """,
        5,
    ),
    "return": (
        """
        .byte 0x48, 0x8b, 0x84, 0x24
        .long 0
        .byte 0xe9
        .long 0
        """,
        13,
    ),
    "fallback": (
        """
        .byte 0x48, 0xb8
        .quad 0
        .byte 0xff, 0xd0
        .byte 0x31, 0xc0
        .byte 0xe9
        .long 0
        """,
        19,
    ),
    "backedge_tick": (
        """
        .byte 0x48, 0x8b, 0x84, 0x24
        .long 0x400
        .byte 0x48, 0x83, 0xc0, 0x01
        .byte 0x48, 0x89, 0x84, 0x24
        .long 0x400
        .byte 0xa8, 0x3f
        .byte 0x75, 0x14
        .byte 0x48, 0xb8
        .quad 0
        .byte 0xff, 0xd0
        .byte 0x85, 0xc0
        .byte 0x0f, 0x85
        .long 0
        """,
        44,
    ),
}


def assemble(triple: str, asm: str) -> bytes:
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "s.s"
        obj = Path(td) / "s.o"
        raw = Path(td) / "s.bin"
        src.write_text(".text\n.globl _stencil\n_stencil:\n" + asm + "\n")
        subprocess.run(
            ["clang", "--target=" + triple, "-c", str(src), "-o", str(obj)],
            check=True,
        )
        subprocess.run(
            ["llvm-objcopy", "-O", "binary", "--only-section=.text", str(obj), str(raw)],
            check=True,
        )
        return raw.read_bytes()


def emit_arch(name: str, triple: str, templates: dict[str, tuple[str, int]]) -> str:
    out = [f"#if defined({name})"]
    for key, (asm, expected) in templates.items():
        data = assemble(triple, asm)
        if len(data) != expected:
            raise SystemExit(f"stencil {key} for {triple}: got {len(data)} bytes, expected {expected}")
        hex_bytes = ", ".join(f"0x{b:02x}" for b in data)
        out.append(f"inline constexpr std::array<std::uint8_t, {expected}> kTier1_{key} = {{{hex_bytes}}};")
    out.append("#endif")
    return "\n".join(out)


def main() -> int:
    body = [
        "// Generated by tools/gen_tier1_stencils.py (Issue #6169). Do not edit.",
        "// LLVM 23 clang assembles each copy-and-patch stencil; runtime patches",
        "// only declared relocation holes (slots/immediates/branches/helpers).",
        emit_arch("__aarch64__", "aarch64-linux-gnu", ARM64_TEMPLATES),
        emit_arch("__x86_64__", "x86_64-linux-gnu", X86_TEMPLATES),
    ]
    OUT.write_text("\n".join(body) + "\n")
    print(f"wrote {OUT.relative_to(ROOT)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
