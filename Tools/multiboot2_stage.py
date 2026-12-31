"""Validate the ELF and Multiboot2 header of the UnDOS Stage 1.5 image."""

import struct

ELF_HEADER_SIZE = 52
ELF_PROGRAM_HEADER_SIZE = 32
ELF_PT_LOAD = 1
ELF_PF_EXECUTE = 1
MULTIBOOT2_HEADER_MAGIC = 0xE85250D6
MULTIBOOT2_SEARCH_LIMIT = 32768
STAGE_IDENTITY_LIMIT = 16 * 1024 * 1024
PHYSICAL_LIMIT = 0x20000000


def _u16(data, offset):
    return struct.unpack_from("<H", data, offset)[0]


def _u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def _validate_header(data, offset):
    magic, architecture, header_length, checksum = struct.unpack_from(
        "<IIII", data, offset
    )
    if (magic != MULTIBOOT2_HEADER_MAGIC or architecture != 0
            or header_length < 24 or header_length & 7
            or header_length > MULTIBOOT2_SEARCH_LIMIT
            or header_length > len(data) - offset
            or (magic + architecture + header_length + checksum) & 0xFFFFFFFF):
        return False

    required_information = {1, 3, 6}
    requested_information = set()
    cursor = offset + 16
    end = offset + header_length
    while cursor < end:
        if end - cursor < 8:
            return False
        tag_type, flags, tag_size = struct.unpack_from("<HHI", data, cursor)
        if tag_size < 8 or tag_size > end - cursor:
            return False
        if tag_type == 0:
            return (flags == 0 and tag_size == 8 and cursor + tag_size == end
                    and required_information <= requested_information)
        if tag_type == 1:
            if flags != 0 or tag_size < 12 or (tag_size - 8) % 4:
                return False
            for position in range(cursor + 8, cursor + tag_size, 4):
                requested_information.add(_u32(data, position))
        next_tag = (tag_size + 7) & ~7
        if next_tag > end - cursor:
            return False
        cursor += next_tag
    return False


def validate_stage_bytes(data):
    if (len(data) < ELF_HEADER_SIZE
            or data[:7] != b"\x7fELF\x01\x01\x01"
            or _u16(data, 16) != 2 or _u16(data, 18) != 3
            or _u32(data, 20) != 1 or _u16(data, 40) != ELF_HEADER_SIZE):
        raise ValueError("Stage 1.5 must be a little-endian ELF32 i386 executable")

    entry = _u32(data, 24)
    program_offset = _u32(data, 28)
    program_entry_size = _u16(data, 42)
    program_count = _u16(data, 44)
    if (program_entry_size != ELF_PROGRAM_HEADER_SIZE or program_count == 0
            or program_count > 128 or program_offset > len(data)
            or program_count * program_entry_size > len(data) - program_offset):
        raise ValueError("Stage 1.5 program-header table is invalid")

    load_segments = []
    entry_is_executable = False
    for index in range(program_count):
        offset = program_offset + index * program_entry_size
        kind, file_offset, virtual, physical, file_size, memory_size, flags, _ = \
            struct.unpack_from("<IIIIIIII", data, offset)
        if kind != ELF_PT_LOAD:
            continue
        if (memory_size < file_size or file_offset > len(data)
                or file_size > len(data) - file_offset
                or physical > PHYSICAL_LIMIT
                or memory_size > PHYSICAL_LIMIT - physical
                or virtual + memory_size > STAGE_IDENTITY_LIMIT
                or virtual + memory_size > 0xFFFFFFFF
                or virtual != physical):
            raise ValueError("Stage 1.5 load segment is invalid")
        segment_end = virtual + memory_size
        load_segments.append((file_offset, file_offset + file_size, virtual,
                              segment_end))
        if flags & ELF_PF_EXECUTE and virtual <= entry < segment_end:
            entry_is_executable = True

    if not load_segments or not entry_is_executable:
        raise ValueError("Stage 1.5 entry point is not in an executable load segment")

    search_end = min(len(data), MULTIBOOT2_SEARCH_LIMIT)
    headers = [offset for offset in range(0, search_end - 15, 8)
               if _u32(data, offset) == MULTIBOOT2_HEADER_MAGIC
               and _validate_header(data, offset)]
    if len(headers) != 1:
        raise ValueError("Stage 1.5 must contain one valid Multiboot2 header in its first 32 KiB")
    header_offset = headers[0]
    header_length = _u32(data, header_offset + 8)
    if not any(file_start <= header_offset
               and header_offset + header_length <= file_end
               for file_start, file_end, _, _ in load_segments):
        raise ValueError("Multiboot2 header is not inside a loadable ELF segment")
    return {
        "entry": entry,
        "header_offset": header_offset,
        "header_length": header_length,
        "load_end": max(segment[3] for segment in load_segments),
    }


def validate_stage(path):
    return validate_stage_bytes(path.read_bytes())