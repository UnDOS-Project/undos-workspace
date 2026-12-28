"""Verify the GRUB runtime shipped with UnDOS."""

import hashlib
from pathlib import Path

RUNTIME_SHA256 = "2f485ade4adf2724245fdf599839b4bc754d3e2c47439463b4c930e86434ec92"


def verify_runtime(directory: Path):
    digest = hashlib.sha256()
    for path in sorted(directory.iterdir(), key=lambda item: item.name):
        if path.is_symlink() or not path.is_file():
            raise ValueError(f"Unexpected GRUB runtime input: {path}")
        digest.update(path.name.encode() + b"\0")
        digest.update(hashlib.sha256(path.read_bytes()).digest())
    if digest.hexdigest() != RUNTIME_SHA256:
        raise ValueError("Shipped GRUB runtime differs from the pinned inventory")
    return RUNTIME_SHA256


def validate_module(path):
    data = path.read_bytes()
    if len(data) < 52 or data[:7] != b"\x7fELF\x01\x01\x01":
        raise ValueError("Direct-loader artifact is not ELF32 little-endian")
    if int.from_bytes(data[16:18], "little") != 1 or int.from_bytes(data[18:20], "little") != 3:
        raise ValueError("Direct-loader artifact is not an i386 relocatable module")
    shoff = int.from_bytes(data[32:36], "little")
    shentsize = int.from_bytes(data[46:48], "little")
    shnum = int.from_bytes(data[48:50], "little")
    shstrndx = int.from_bytes(data[50:52], "little")
    if shentsize != 40 or not shnum or shnum > 4096 or shstrndx >= shnum:
        raise ValueError("Direct-loader ELF section table is invalid")
    if shoff > len(data) or shnum * shentsize > len(data) - shoff:
        raise ValueError("Direct-loader ELF section table is truncated")
    string_header = data[shoff + shstrndx * shentsize:
                         shoff + (shstrndx + 1) * shentsize]
    string_offset = int.from_bytes(string_header[16:20], "little")
    string_size = int.from_bytes(string_header[20:24], "little")
    if string_offset > len(data) or string_size > len(data) - string_offset:
        raise ValueError("Direct-loader ELF section-name table is truncated")
    names = data[string_offset:string_offset + string_size]
    sections = {}
    for index in range(shnum):
        header = data[shoff + index * shentsize:shoff + (index + 1) * shentsize]
        name_offset = int.from_bytes(header[0:4], "little")
        if name_offset >= len(names):
            raise ValueError("Direct-loader ELF section name is out of range")
        terminator = names.find(b"\0", name_offset)
        if terminator < 0:
            raise ValueError("Direct-loader ELF section name is unterminated")
        section_name = names[name_offset:terminator].decode("ascii", "strict")
        offset = int.from_bytes(header[16:20], "little")
        size = int.from_bytes(header[20:24], "little")
        if index and offset > len(data):
            raise ValueError("Direct-loader ELF section exceeds the file")
        if index and size > len(data) - offset:
            raise ValueError("Direct-loader ELF section exceeds the file")
        if section_name:
            sections[section_name] = data[offset:offset + size]
    required = {".modname", ".moddeps", ".module_license"}
    if not required.issubset(sections):
        raise ValueError("Direct-loader module metadata sections are incomplete")
    if b"undos_direct" not in sections[".modname"]:
        raise ValueError("Direct-loader module name metadata is invalid")
    if b"LICENSE=GPLv3+" not in sections[".module_license"]:
        raise ValueError("Direct-loader license metadata is invalid")
    for dependency in (b"boot", b"mmap", b"relocator", b"gzio"):
        if dependency not in sections[".moddeps"]:
            raise ValueError(f"Direct-loader dependency is missing: {dependency.decode()}")
    return len(data)

