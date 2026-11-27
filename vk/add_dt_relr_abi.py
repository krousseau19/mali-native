#!/usr/bin/env python3
"""
Add a GLIBC_ABI_DT_RELR dependency to libc.so.6 in .gnu.version_r of a copied
aarch64 ELF shared library so upstream glibc >= 2.36 accepts DT_RELR.
"""
import struct
import sys

PT_LOAD = 1
PT_DYNAMIC = 2

DT_NULL = 0
DT_STRTAB = 5
DT_STRSZ = 10
DT_RELR = 36
DT_VERNEED = 0x6FFFFFFE
DT_VERNEEDNUM = 0x6FFFFFFF


def elf_hash(name: bytes) -> int:
    h = 0
    for b in name:
        h = ((h << 4) + b) & 0xFFFFFFFF
        g = h & 0xF0000000
        if g:
            h ^= g >> 24
        h &= ~g & 0xFFFFFFFF
    return h


def read_cstr(buf: bytes, off: int) -> bytes:
    end = buf.index(b"\x00", off)
    return buf[off:end]


def vaddr_to_off(phdrs, vaddr: int) -> int:
    for p in phdrs:
        if p["p_type"] == PT_LOAD:
            if p["p_vaddr"] <= vaddr < p["p_vaddr"] + p["p_filesz"]:
                return p["p_offset"] + (vaddr - p["p_vaddr"])
    raise ValueError(f"vaddr {hex(vaddr)} not found in any PT_LOAD")


def parse_phdrs(data: bytes, e_phoff: int, e_phentsize: int, e_phnum: int):
    phdrs = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        fields = struct.unpack_from("<IIQQQQQQ", data, off)
        phdrs.append(
            {
                "idx": i,
                "hdr_off": off,
                "p_type": fields[0],
                "p_flags": fields[1],
                "p_offset": fields[2],
                "p_vaddr": fields[3],
                "p_paddr": fields[4],
                "p_filesz": fields[5],
                "p_memsz": fields[6],
                "p_align": fields[7],
            }
        )
    return phdrs


def parse_shdrs(data: bytes, e_shoff: int, e_shentsize: int, e_shnum: int):
    shdrs = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        fields = struct.unpack_from("<IIQQQQIIQQ", data, off)
        shdrs.append(
            {
                "idx": i,
                "sh_name": fields[0],
                "sh_type": fields[1],
                "sh_flags": fields[2],
                "sh_addr": fields[3],
                "sh_offset": fields[4],
                "sh_size": fields[5],
                "sh_link": fields[6],
                "sh_info": fields[7],
                "sh_addralign": fields[8],
                "sh_entsize": fields[9],
            }
        )
    return shdrs


def patch_elf(path: str):
    with open(path, "rb") as f:
        data = bytearray(f.read())

    assert data[:4] == b"\x7fELF", "Not an ELF file"
    assert data[4] == 2 and data[5] == 1, "Only 64-bit little-endian ELF supported"

    (
        e_phoff,
        e_shoff,
        e_flags,
        e_ehsize,
        e_phentsize,
        e_phnum,
        e_shentsize,
        e_shnum,
        e_shstrndx,
    ) = struct.unpack_from("<QQIHHHHHH", data, 32)

    phdrs = parse_phdrs(data, e_phoff, e_phentsize, e_phnum)
    shdrs = parse_shdrs(data, e_shoff, e_shentsize, e_shnum) if e_shoff and e_shnum else []

    dyn_phdr = next((p for p in phdrs if p["p_type"] == PT_DYNAMIC), None)
    assert dyn_phdr is not None, "No PT_DYNAMIC"

    dyn_entries = {}
    dyn_pos = {}
    pos = dyn_phdr["p_offset"]
    while pos < dyn_phdr["p_offset"] + dyn_phdr["p_filesz"]:
        d_tag, d_val = struct.unpack_from("<qQ", data, pos)
        dyn_entries[d_tag] = d_val
        dyn_pos[d_tag] = pos
        if d_tag == DT_NULL:
            break
        pos += 16

    if DT_RELR not in dyn_entries:
        print(f"{path}: no DT_RELR, nothing to do")
        return

    strtab_vaddr = dyn_entries[DT_STRTAB]
    strsz = dyn_entries[DT_STRSZ]
    verneed_vaddr = dyn_entries[DT_VERNEED]
    verneednum = dyn_entries[DT_VERNEEDNUM]

    strtab_off = vaddr_to_off(phdrs, strtab_vaddr)
    verneed_off = vaddr_to_off(phdrs, verneed_vaddr)
    dynstr = bytes(data[strtab_off : strtab_off + strsz])

    # Parse VERNEED
    verneeds = []
    cur = verneed_off
    max_other = 1
    already_present = False
    for _ in range(verneednum):
        vn_version, vn_cnt, vn_file, vn_aux, vn_next = struct.unpack_from("<HHIII", data, cur)
        file_name = read_cstr(dynstr, vn_file)
        auxs = []
        acur = cur + vn_aux
        for _ in range(vn_cnt):
            vna_hash, vna_flags, vna_other, vna_name, vna_next = struct.unpack_from(
                "<IHHII", data, acur
            )
            aname = read_cstr(dynstr, vna_name)
            if aname == b"GLIBC_ABI_DT_RELR":
                already_present = True
            if vna_other > max_other:
                max_other = vna_other
            auxs.append(
                {
                    "vna_hash": vna_hash,
                    "vna_flags": vna_flags,
                    "vna_other": vna_other,
                    "vna_name": vna_name,
                }
            )
            if vna_next == 0:
                break
            acur += vna_next
        verneeds.append(
            {
                "vn_version": vn_version,
                "vn_file": vn_file,
                "file_name": file_name,
                "auxs": auxs,
            }
        )
        if vn_next == 0:
            break
        cur += vn_next

    if already_present:
        print(f"{path}: GLIBC_ABI_DT_RELR already present")
        return

    # Append "GLIBC_ABI_DT_RELR\0" to a new dynstr copy
    new_str_off = len(dynstr)
    new_dynstr = dynstr + b"GLIBC_ABI_DT_RELR\x00"

    libc_vn = next((vn for vn in verneeds if vn["file_name"] == b"libc.so.6"), None)
    assert libc_vn is not None, "No libc.so.6 entry in .gnu.version_r"
    libc_vn["auxs"].append(
        {
            "vna_hash": elf_hash(b"GLIBC_ABI_DT_RELR"),
            "vna_flags": 0,
            "vna_other": max_other + 1,
            "vna_name": new_str_off,
        }
    )

    # Rebuild .gnu.version_r
    new_verneed = bytearray()
    for i, vn in enumerate(verneeds):
        auxs = vn["auxs"]
        block_size = 16 + 16 * len(auxs)
        vn_next = block_size if i + 1 < len(verneeds) else 0
        vn_aux = 16 if auxs else 0
        new_verneed += struct.pack(
            "<HHIII", vn["vn_version"], len(auxs), vn["vn_file"], vn_aux, vn_next
        )
        for j, a in enumerate(auxs):
            vna_next = 16 if j + 1 < len(auxs) else 0
            new_verneed += struct.pack(
                "<IHHII", a["vna_hash"], a["vna_flags"], a["vna_other"], a["vna_name"], vna_next
            )

    # Find the highest-offset PT_LOAD segment; require p_filesz == p_memsz so we can extend it cleanly
    loads = [p for p in phdrs if p["p_type"] == PT_LOAD]
    last_load = max(loads, key=lambda p: p["p_offset"] + p["p_filesz"])
    assert (
        last_load["p_filesz"] == last_load["p_memsz"]
    ), f"Last PT_LOAD has p_filesz ({last_load['p_filesz']}) != p_memsz ({last_load['p_memsz']}); run patchelf first"

    # Detach existing section headers if they sit at the end of the file
    shdr_bytes = b""
    if e_shoff and e_shnum:
        shdr_end = e_shoff + e_shentsize * e_shnum
        shdr_bytes = bytes(data[e_shoff:shdr_end])
        if shdr_end == len(data):
            del data[e_shoff:shdr_end]

    # Ensure data extends at least to end of last_load
    seg_end_off = last_load["p_offset"] + last_load["p_filesz"]
    if len(data) < seg_end_off:
        data.extend(b"\x00" * (seg_end_off - len(data)))

    # Align append offset to 16 bytes
    append_off = (len(data) + 15) & ~15
    if append_off > len(data):
        data.extend(b"\x00" * (append_off - len(data)))

    append_vaddr = last_load["p_vaddr"] + (append_off - last_load["p_offset"])

    new_strtab_off = append_off
    new_strtab_vaddr = append_vaddr
    data.extend(new_dynstr)

    # Align verneed to 8 bytes
    pad = (8 - (len(data) % 8)) % 8
    data.extend(b"\x00" * pad)

    new_verneed_off = len(data)
    new_verneed_vaddr = last_load["p_vaddr"] + (new_verneed_off - last_load["p_offset"])
    data.extend(new_verneed)

    new_seg_filesz = len(data) - last_load["p_offset"]
    # Update last_load phdr (p_filesz and p_memsz)
    struct.pack_into(
        "<QQ", data, last_load["hdr_off"] + 32, new_seg_filesz, new_seg_filesz
    )

    # Update .dynamic entries
    struct.pack_into("<Q", data, dyn_pos[DT_STRTAB] + 8, new_strtab_vaddr)
    struct.pack_into("<Q", data, dyn_pos[DT_STRSZ] + 8, len(new_dynstr))
    struct.pack_into("<Q", data, dyn_pos[DT_VERNEED] + 8, new_verneed_vaddr)

    # Update section headers and re-append them at the end of the file
    if shdrs:
        # Align shdr table to 8 bytes
        pad = (8 - (len(data) % 8)) % 8
        data.extend(b"\x00" * pad)
        new_e_shoff = len(data)

        shstr = shdrs[e_shstrndx]
        shstr_bytes = bytes(data[shstr["sh_offset"] : shstr["sh_offset"] + shstr["sh_size"]])
        for s in shdrs:
            sname = read_cstr(shstr_bytes, s["sh_name"])
            if sname == b".dynstr":
                s["sh_addr"] = new_strtab_vaddr
                s["sh_offset"] = new_strtab_off
                s["sh_size"] = len(new_dynstr)
            elif sname == b".gnu.version_r":
                s["sh_addr"] = new_verneed_vaddr
                s["sh_offset"] = new_verneed_off
                s["sh_size"] = len(new_verneed)
            data.extend(
                struct.pack(
                    "<IIQQQQIIQQ",
                    s["sh_name"],
                    s["sh_type"],
                    s["sh_flags"],
                    s["sh_addr"],
                    s["sh_offset"],
                    s["sh_size"],
                    s["sh_link"],
                    s["sh_info"],
                    s["sh_addralign"],
                    s["sh_entsize"],
                )
            )
        struct.pack_into("<Q", data, 40, new_e_shoff)

    with open(path, "wb") as f:
        f.write(data)
    print(f"{path}: patched successfully (added GLIBC_ABI_DT_RELR, version {max_other + 1})")


if __name__ == "__main__":
    for p in sys.argv[1:]:
        patch_elf(p)
