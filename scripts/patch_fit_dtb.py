#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
在 FIT 里就地改内嵌 DTB 的属性，并重算该子镜像的 crc32 校验。

用途：6.18.52 (PonWrt 系) 的 zx279131-spifc 驱动是内建的、无模块参数，
只能通过改 DTB 里的 SPI 参数来验证时序问题（例如把 spi-max-frequency
从 25 MHz 降到 10 MHz、spi-rx-bus-width 从 2 改成 1）。

用法：
  python3 patch_fit_dtb.py base.bin out.itb --fit-off 480 \
      --node soc/spi@10d0f000/flash@0 \
      --set spi-max-frequency=u32:10000000 \
      --set spi-rx-bus-width=u32:1

说明：
  * 只支持"等长替换"，属性长度不变，所以不会改动 FIT 布局，也不需要 mkimage。
  * 改完自动重算 /images/<subimage>/hash-1 的 crc32（FIT 默认用 crc32 校验）。
  * --fit-off 是 FIT 在整个镜像文件里的偏移（NAND dump 常见 0x1e0=480）。
"""
import argparse
import struct
import sys
import zlib

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE, FDT_END_NODE, FDT_PROP, FDT_NOP, FDT_END = 1, 2, 3, 4, 9


def fdt_header(blob):
    if len(blob) < 40:
        raise ValueError("数据太短，不是 FDT")
    magic, totalsize, off_struct, off_strings, off_rsvmap, version, \
        last_comp, boot_cpuid, size_strings, size_struct = struct.unpack(">10I", blob[:40])
    if magic != FDT_MAGIC:
        raise ValueError("FDT magic 不对: 0x%08x" % magic)
    return dict(totalsize=totalsize, off_struct=off_struct, off_strings=off_strings,
                size_strings=size_strings, size_struct=size_struct, version=version)


def walk(blob):
    """遍历 FDT，返回 [(path, prop_name, value_offset_in_blob, length, value)]"""
    h = fdt_header(blob)
    sb = blob[h["off_struct"]:h["off_struct"] + h["size_struct"]]
    st = blob[h["off_strings"]:h["off_strings"] + h["size_strings"]]
    i, path, out = 0, [], []
    while i < len(sb):
        tok = struct.unpack(">I", sb[i:i + 4])[0]
        i += 4
        if tok == FDT_BEGIN_NODE:
            end = sb.index(b"\x00", i)
            path.append(sb[i:end].decode("utf-8", "replace"))
            i = (end + 4) & ~3
        elif tok == FDT_END_NODE:
            if path:
                path.pop()
        elif tok == FDT_PROP:
            length = struct.unpack(">I", sb[i:i + 4])[0]; i += 4
            nameoff = struct.unpack(">I", sb[i:i + 4])[0]; i += 4
            vstart = i
            value = sb[i:i + length]
            i = (i + length + 3) & ~3
            name = st[nameoff:st.index(b"\x00", nameoff)].decode("utf-8", "replace")
            out.append(("/".join(path).lstrip("/"), name, vstart + h["off_struct"], length, value))
        elif tok == FDT_NOP:
            continue
        elif tok == FDT_END:
            break
        else:
            raise ValueError("未知 FDT token: 0x%x" % tok)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("base")
    ap.add_argument("out")
    ap.add_argument("--fit-off", type=lambda s: int(s, 0), default=480)
    ap.add_argument("--node", required=True, help="目标节点路径，例如 soc/spi@10d0f000/flash@0")
    ap.add_argument("--set", action="append", required=True,
                    help="prop=u32:123 或 prop=bytes:00112233")
    ap.add_argument("--fdt-image", default="fdt-1", help="FIT 里 fdt 子镜像名，默认 fdt-1")
    args = ap.parse_args()

    data = bytearray(open(args.base, "rb").read())
    base = args.fit_off
    totalsize = struct.unpack(">I", data[base + 4:base + 8])[0]
    fit = bytes(data[base:base + totalsize])
    print("FIT: offset=%d size=%d" % (base, totalsize))

    fit_props = walk(fit)
    fd = [p for p in fit_props if p[0] == "images/" + args.fdt_image and p[1] == "data"]
    if not fd:
        sys.exit("FIT 里找不到 images/%s:data" % args.fdt_image)
    fdt_abs = base + fd[0][2]
    fdt_len = fd[0][3]
    print("内嵌 DTB: 绝对偏移=%d 长度=%d" % (fdt_abs, fdt_len))

    inner = bytes(data[fdt_abs:fdt_abs + fdt_len])
    ih = fdt_header(inner)
    inner_struct = ih["off_struct"]
    props = walk(inner)

    for spec in args.set:
        name, _, val = spec.partition("=")
        kind, _, payload = val.partition(":")
        if kind == "u32":
            newval = struct.pack(">I", int(payload, 0))
        elif kind == "bytes":
            newval = bytes.fromhex(payload)
        else:
            sys.exit("不支持的取值类型: %s" % kind)
        hit = [p for p in props if p[0] == args.node and p[1] == name]
        if not hit:
            sys.exit("节点 %s 下找不到属性 %s" % (args.node, name))
        _, _, voff, vlen, oldval = hit[0]
        if vlen != len(newval):
            sys.exit("属性 %s 长度 %d != 新值长度 %d，只能等长替换" % (name, vlen, len(newval)))
        abs_off = fdt_abs + voff  # voff 已含 off_struct
        print("  %s: %s -> %s" % (name, oldval.hex(), newval.hex()))
        data[abs_off:abs_off + len(newval)] = newval

    new_inner = bytes(data[fdt_abs:fdt_abs + fdt_len])
    crc = zlib.crc32(new_inner) & 0xFFFFFFFF
    hv = [p for p in fit_props
          if p[0] == "images/%s/hash-1" % args.fdt_image and p[1] == "value"]
    if hv:
        h_abs = base + hv[0][2]
        old = bytes(data[h_abs:h_abs + 4]).hex()
        data[h_abs:h_abs + 4] = struct.pack(">I", crc)
        print("重算 %s crc32: %s -> %08x" % (args.fdt_image, old, crc))
    else:
        print("警告: 没有找到 hash 节点，跳过校验更新")

    open(args.out, "wb").write(bytes(data[base:base + totalsize]))
    print("已写出 %s (%d 字节)" % (args.out, totalsize))


if __name__ == "__main__":
    main()