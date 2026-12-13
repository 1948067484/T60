#!/usr/bin/env python3
"""从 zx279131-xpon.ko 里定位 SerDes 96 字节默认表的来源与内容。"""
import os, sys, struct
from elftools.elf.elffile import ELFFile
from capstone import Cs, CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN
from capstone.arm64 import ARM64_OP_REG, ARM64_OP_IMM, ARM64_OP_MEM

KO = os.environ.get("XPON_KO", "zx279131-xpon.ko")
f = open(KO, "rb")
elf = ELFFile(f)
text = elf.get_section_by_name(".text").data()
rodata = elf.get_section_by_name(".rodata").data()
symtab = elf.get_section_by_name(".symtab")
rela = elf.get_section_by_name(".rela.text")

# 符号表
syms = []
for s in symtab.iter_symbols():
    sec = s["st_shndx"]
    if isinstance(sec, str):
        sec = str(sec)
    syms.append((s.name, s["st_value"], s["st_size"], sec))

# 重定位：offset -> (symname, addend, type)
rel = {}
for r in rela.iter_relocations():
    s = symtab.get_symbol(r["r_info_sym"])
    off = r["r_offset"]
    addend = r["r_addend"]
    rel[off] = (s.name, addend, r["r_info_type"])

def find_func(name):
    for n, v, sz, sec in syms:
        if n == name:
            return v, sz
    return None

def read_cstr(secbytes, off):
    e = secbytes.find(b"\0", off)
    return secbytes[off:e].decode("latin1")

def srodata(off, n=96):
    return rodata[off:off+n]

md = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)
md.detail = True

target = sys.argv[1] if len(sys.argv) > 1 else "zx_xpon_hw_start_locked"
got = find_func(target)
if not got:
    print("no such func"); sys.exit(1)
start, size = got
print(f"== {target} @0x{start:x} size {size} ==")

regs = {}
hits = []
for ins in md.disasm(text[start:start+size], start):
    line = f"{ins.address:06x}: {ins.mnemonic:8s} {ins.op_str}"
    tag = ""
    # 解析 adrp/add 目标
    if ins.mnemonic == "adrp":
        rd = ins.reg_name(ins.operands[0].reg)
        imm = ins.operands[1].imm
        r = rel.get(ins.address)
        if r:
            sym, add, typ = r
            sy = [s for s in syms if s[0] == sym]
            base = sy[0][1] if sy else 0
            regs[rd] = ("sym", sym, base + add, ins.address)
            tag = f"  ; -> {sym}+0x{add:x} (sec {sy[0][3] if sy else '?'}, off 0x{base+add:x})"
        else:
            regs[rd] = ("va", None, imm << 12, ins.address)
            tag = f"  ; adrp bare 0x{imm<<12:x}"
    elif ins.mnemonic == "add" and len(ins.operands) == 3:
        d, s1, s2 = ins.operands
        if d.type == ARM64_OP_REG and s1.type == ARM64_OP_REG and s2.type in (ARM64_OP_IMM,):
            r1 = ins.reg_name(s1.reg)
            if r1 in regs and regs[r1][0] == "sym":
                _, sym, addr, _ = regs[r1]
                total = addr + s2.imm
                regs[ins.reg_name(d.reg)] = ("sym", sym, total, ins.address)
                tag = f"  ; = {sym}+0x{total - [s for s in syms if s[0]==sym][0][1]:x} (off 0x{total:x})"
    if "memcpy" in ins.op_str or ins.mnemonic == "bl":
        r = rel.get(ins.address)
        if r:
            tag = f"  ; bl {r[0]}+0x{r[1]:x}"
    if ins.mnemonic in ("mov", "movz") and ins.op_str in ("x2, #0x60", "w2, #0x60", "x2, #96", "w2, #96"):
        hits.append((ins.address, line))
        tag = "  <<<< 96 字节长度"
    if tag:
        print(line + tag)

print("\n=== 96 字节长度出现位置 ===")
for a, l in hits:
    print(hex(a), l)
