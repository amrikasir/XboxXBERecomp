# Flat ELF of an XBE for Ghidra: the image at its load address, recompiler functions and config names as symbols.
# usage, from the game repo after a build: python sdk/tools/symbols/xbe2elf.py config/game.toml game.elf
import re
import struct
import sys
import tomllib
from pathlib import Path


def load(path, cfg):
    t = tomllib.loads(path.read_text())
    for inc in t.get('includes', []):
        load(path.parent / inc, cfg)
    for k in ('xbe', 'functions', 'symbols'):
        cfg.setdefault(k, {}).update(t.get(k, {}))
    return cfg


cfg_path, out = Path(sys.argv[1]), Path(sys.argv[2])
cfg = load(cfg_path, {})
root = cfg_path.parent.parent
d = (root / cfg['xbe']['path']).read_bytes()
u32 = lambda o: struct.unpack_from('<I', d, o)[0]
# XBE header: base, headers size, image size; entry is xored with retail key, else debug key
base, hsize, isize = u32(0x104), u32(0x108), u32(0x10C)
entry = u32(0x128) ^ 0xA8FC57AB
if not base <= entry < base + isize:
    entry = u32(0x128) ^ 0x94859D4B

img = bytearray(isize)
img[:hsize] = d[:hsize]
# Section headers XBE: 56 bytes per section (va, vs, raw, rs)
for i in range(u32(0x11C)):
    va, vs, raw, rs = struct.unpack_from('<IIII', d, u32(0x120) - base + i * 56 + 4)
    n = min(vs, rs)
    img[va - base:va - base + n] = d[raw:raw + n]

names = {}
mapping = root / cfg['xbe']['out'] / 'x86_func_mapping.cpp'
if mapping.exists():
    for a in re.findall(r'\{0x([0-9A-F]+)u, sub_', mapping.read_text()):
        names[int(a, 16)] = 'sub_%08X' % int(a, 16)
for va, name in cfg['functions'].items():
    names[int(va, 0)] = name.replace('::', '_')
for name, va in cfg['symbols'].items():
    if va:
        names[va] = name

# --- Merakit ELF 32-bit (x86) ---
# ELF Header Size: 52 bytes
# Program Header Size: 32 bytes (1 segment PT_LOAD)
# Section Header Size: 40 bytes per section

ehdr_size = 52
phdr_size = 32
shdr_size = 40

# Offset layout dalam file ELF akhir:
# 0x0000        : ELF Header
# 0x0034        : Program Header (PT_LOAD)
# 0x1000        : Flat Image Payload (dimulai dari offset 0x1000 agar alokasi page-aligned)
# ert           : Symbol Table (.symtab)
# ert + sym_sz  : String Table (.strtab)
# ert + sym_sz + str_sz : Section Header String Table (.shstrtab)
# shdr_offset   : Section Headers Table

payload_offset = 0x1000
img_sz_aligned = (isize + 0xFFF) & ~0xFFF

# Membangun String Table (.strtab) dan Symbol Table (.symtab)
# Symbol 0 selalu null symbol (STN_UNDEF)
strtab = bytearray(b'\0')
symtab = bytearray(struct.pack('<IIIBBH', 0, 0, 0, 0, 0, 0))

exp = sorted(names)
for va in exp:
    sym_name = names[va].encode() + b'\0'
    name_off = len(strtab)
    strtab += sym_name
    # STT_FUNC (0x02) | STB_GLOBAL (0x10) = 0x12 (st_info), st_shndx = 1 (.text / flat segment)
    symtab += struct.pack('<IIIBBH', name_off, va, 0, 0x12, 0, 1)

ert = payload_offset + isize
sym_offset = ert
str_offset = sym_offset + len(symtab)

# Section Header String Table (.shstrtab)
shstrtab = b'\0.text\0.symtab\0.strtab\0.shstrtab\0'
shstr_offset = str_offset + len(strtab)

shdr_offset = (shstr_offset + len(shstrtab) + 0xF) & ~0xF

# 1. ELF Header (32-bit, Little Endian, x86)
# e_ident: \x7fELF, 1=32bit, 1=LE, 1=Version, 0=SYSV, 8x0 pad
e_ident = b'\x7fELF\x01\x01\x01\x00' + b'\x00' * 8
ehdr = struct.pack(
    '<16sHHIIIIIHHHHHH',
    e_ident,
    2,              # e_type: ET_EXEC
    3,              # e_machine: EM_386 (x86)
    1,              # e_version: EV_CURRENT
    entry,          # e_entry
    ehdr_size,      # e_phoff
    shdr_offset,    # e_shoff
    0,              # e_flags
    ehdr_size,      # e_ehsize
    phdr_size,      # e_phentsize
    1,              # e_phnum (1 segment PT_LOAD)
    shdr_size,      # e_shentsize
    5,              # e_shnum (Null, .text, .symtab, .strtab, .shstrtab)
    4               # e_shstrndx (Indeks .shstrtab)
)

# 2. Program Header (PT_LOAD)
phdr = struct.pack(
    '<IIIIIIII',
    1,              # p_type: PT_LOAD
    0,              # p_offset (memuat dari awal file)
    base - payload_offset, # p_vaddr
    base - payload_offset, # p_paddr
    payload_offset + isize, # p_filesz
    payload_offset + isize, # p_memsz
    7,              # p_flags: PF_R | PF_W | PF_X (Read, Write, Execute)
    0x1000          # p_align
)

# 3. Section Headers (5 sections: NULL, .text, .symtab, .strtab, .shstrtab)
shndx_null = struct.pack('<IIIIIIII', 0, 0, 0, 0, 0, 0, 0, 0)
shndx_text = struct.pack(
    '<IIIIIIII',
    1,              # sh_name (.text)
    1,              # sh_type: SHT_PROGBITS
    6,              # sh_flags: SHF_ALLOC | SHF_EXECINSTR
    base,           # sh_addr
    payload_offset, # sh_offset
    isize,          # sh_size
    0, 0, 0x10, 0
)
shndx_symtab = struct.pack(
    '<IIIIIIII',
    7,              # sh_name (.symtab)
    2,              # sh_type: SHT_SYMTAB
    0,              # sh_flags
    0,              # sh_addr
    sym_offset,     # sh_offset
    len(symtab),    # sh_size
    3,              # sh_link (Indeks .strtab)
    1,              # sh_info (Indeks simbol lokal pertama)
    4,              # sh_addralign
    16              # sh_entsize (16 bytes per ELF32_Sym)
)
shndx_strtab = struct.pack(
    '<IIIIIIII',
    15,             # sh_name (.strtab)
    3,              # sh_type: SHT_STRTAB
    0,              # sh_flags
    0,              # sh_addr
    str_offset,     # sh_offset
    len(strtab),    # sh_size
    0, 0, 1, 0
)
shndx_shstrtab = struct.pack(
    '<IIIIIIII',
    23,             # sh_name (.shstrtab)
    3,              # sh_type: SHT_STRTAB
    0,              # sh_flags
    0,              # sh_addr
    shstr_offset,   # sh_offset
    len(shstrtab),  # sh_size
    0, 0, 1, 0
)

shdrs = shndx_null + shndx_text + shndx_symtab + shndx_strtab + shndx_shstrtab

# --- Penggabungan Seluruh Data File ELF ---
file_size = shdr_offset + len(shdrs)
elf_out = bytearray(file_size)

elf_out[:len(ehdr)] = ehdr
elf_out[ehdr_size:ehdr_size + len(phdr)] = phdr
elf_out[payload_offset:payload_offset + isize] = img
elf_out[sym_offset:sym_offset + len(symtab)] = symtab
elf_out[str_offset:str_offset + len(strtab)] = strtab
elf_out[shstr_offset:shstr_offset + len(shstrtab)] = shstrtab
elf_out[shdr_offset:shdr_offset + len(shdrs)] = shdrs

out.write_bytes(elf_out)
print(out, len(exp), 'symbols exported to ELF')
