#!/usr/bin/env python3
"""提取 zx279131-xpon.ko 里 SerDes/PP/PLL 的初始化序列（hw_start_locked）。"""
import os, struct
from elftools.elf.elffile import ELFFile
from capstone import Cs, CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN
from capstone.arm64 import ARM64_OP_REG, ARM64_OP_IMM, ARM64_OP_MEM

KO = os.environ.get("XPON_KO", "zx279131-xpon.ko")
f = open(KO, "rb"); elf = ELFFile(f)
text = elf.get_section_by_name(".text").data()
rodata = elf.get_section_by_name(".rodata").data()
symtab = elf.get_section_by_name(".symtab")
rela = elf.get_section_by_name(".rela.text")

syms = {s.name: (s["st_value"], s["st_size"]) for s in symtab.iter_symbols() if s.name}
rel = {}
for r in rela.iter_relocations():
    s = symtab.get_symbol(r["r_info_sym"])
    rel[r["r_offset"]] = (s.name, r["r_addend"], r["r_info_type"])

md = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN); md.detail = True
start, size = syms["zx_xpon_hw_start_locked"]
ins_list = list(md.disasm(text[start:start+size], start))

def call_target(ins):
    r = rel.get(ins.address)
    if r and r[0]:
        return r[0]
    if ins.mnemonic == "bl":
        return f"0x{ins.operands[0].imm:x}"
    return None

# 找 serdes_write 的地址：被反复调用、且第二个参数是奇特的 offset
calls = {}
for ins in ins_list:
    t = call_target(ins)
    if t and t.startswith("0x"):
        calls[t] = calls.get(t, 0) + 1
print("本地调用次数 top:", sorted(calls.items(), key=lambda x: -x[1])[:5])

SERDES_WRITE = "0x30c0"

# 回溯寄存器立即数
def collect_args(idx):
    regs = {}
    j = idx - 1
    steps = 0
    while j >= 0 and steps < 12:
        ins = ins_list[j]
        if ins.mnemonic in ("mov", "movz", "movn", "orr") and len(ins.operands) == 2:
            d, s = ins.operands
            if d.type == ARM64_OP_REG and s.type == ARM64_OP_IMM:
                rd = ins.reg_name(d.reg)
                if rd not in regs:
                    regs[rd] = s.imm
        j -= 1; steps += 1
    return regs

seq = []
for i, ins in enumerate(ins_list):
    if call_target(ins) == SERDES_WRITE:
        a = collect_args(i)
        off = a.get("w1", a.get("x1")); val = a.get("w2", a.get("x2"))
        wid = a.get("w3", a.get("x3")); sh = a.get("w4", a.get("x4"))
        seq.append((ins.address, off, val, wid, sh))

print(f"\n=== serdes_write 调用 {len(seq)} 次 ===")
for a, off, val, wid, sh in seq:
    f_ = lambda x: ("?" if x is None else (hex(x) if isinstance(x, int) else str(x)))
    print(f"0x{a:05x}: off={f_(off):>8} val={f_(val):>10} width={f_(wid):>4} shift={f_(sh):>3}")

print("\n=== 96 字节默认表 (.rodata+0x850) ===")
tb = rodata[0x850:0x850+0x60]
for i in range(0, 96, 16):
    print("  " + " ".join(f"0x{w:08x}," for w in struct.unpack_from("<4I", tb, i)))
