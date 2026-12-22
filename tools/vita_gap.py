"""Prints how many bytes of padding a linked Vita ELF needs, to get around a crash in vita-elf-create.

Usage:   python tools/vita_gap.py ELF
  ELF    the linked program, such as build/vita/so1.elf (required)
Prints one number; 0 means that no padding is needed. The file is only read. The Makefile runs this and adds the
padding. Needs only Python.

vita-elf-create (VitaSDK, Aug 2026 build) crashes with heap corruption when the code segment of the ELF ends within a few
hundred bytes of the data segment, which the linker puts at the next 128 KiB boundary. The padding pushes the code
segment past that boundary."""
import struct, sys

MIN_GAP = 0x2000

d = open(sys.argv[1], 'rb').read()
phoff, = struct.unpack_from('<I', d, 0x1C)
phentsize, phnum = struct.unpack_from('<HH', d, 0x2A)
loads = []
for i in range(phnum):
    t, off, va, pa, fs, ms, fl, al = struct.unpack_from('<8I', d, phoff + i * phentsize)
    if t == 1:
        loads.append((va, ms))
(tva, tms), (dva, _) = loads[0], loads[1]
gap = dva - (tva + tms)
print(0 if gap >= MIN_GAP else gap + MIN_GAP)
