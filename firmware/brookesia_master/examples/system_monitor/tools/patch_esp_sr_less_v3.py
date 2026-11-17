#!/usr/bin/env python3
"""Make esp-sr usable on ESP32-P4 rev < 3.0 with ESP-IDF 6.x.

esp-sr 2.4.4 ships two sets of prebuilt libraries:

* ``lib/esp32p4``          -- for P4 rev >= 3.0 (new PIE encodings).
* ``lib/esp32p4_less_v3``  -- for P4 rev < 3.0 (our chip, rev v1.3).

Using the rev >= 3.0 set on an older chip crashes at runtime with an access
fault inside ``dl_esp32p4_sr_memcpy`` (the ``esp.ld.128`` PIE instruction is
not available there).  esp-sr's CMakeLists however refuses to select the
``less_v3`` set on ESP-IDF 6.x, and those archives were assembled with an
older binutils whose vendor relocation number (0x43) is now interpreted as
``R_RISCV_RVC_LUI`` by the IDF 6.x linker, which fails with::

    relocation truncated to fit: R_RISCV_RVC_LUI against `.L0^B1'

This script fixes both problems:

1. Re-tags the stale 0x43 relocations as ``R_RISCV_ESP_LP_OFFSET_12`` (0xc1).
   The instruction bytes already contain the correct loop offset.
2. Removes the "IDF <= 5.5 only" guard from esp-sr's CMakeLists.txt so the
   ``less_v3`` libraries and headers are selected on IDF 6.x.

The script is idempotent; run it again after the component is re-downloaded::

    python patch_esp_sr_less_v3.py <path-to-espressif__esp-sr>
"""

from __future__ import annotations

import struct
import sys
from pathlib import Path

OLD_TYPE = 0x43
NEW_TYPE = 0xC1  # R_RISCV_ESP_LP_OFFSET_12

SHT_REL = 9
SHT_RELA = 4

OLD_CMAKE_BLOCK = """    if(CONFIG_IDF_TARGET_ESP32P4 AND IDF_VERSION_MAJOR EQUAL 5)
        if(CONFIG_ESP32P4_SELECTS_REV_LESS_V3 OR IDF_VERSION_MINOR LESS 5)
            set(TARGET_LIB_PATH "esp32p4_less_v3")
        endif()
    endif()

    if(CONFIG_ESP32P4_SELECTS_REV_LESS_V3 AND IDF_VERSION_MAJOR EQUAL 6)
        message(FATAL_ERROR "ESP-SR only support ESP32P4 rev less v3 on ESP-IDF v5.5 or earlier")
    endif()
"""

NEW_CMAKE_BLOCK = """    if(CONFIG_IDF_TARGET_ESP32P4)
        if(CONFIG_ESP32P4_SELECTS_REV_LESS_V3 OR (IDF_VERSION_MAJOR EQUAL 5 AND IDF_VERSION_MINOR LESS 5))
            set(TARGET_LIB_PATH "esp32p4_less_v3")
        endif()
    endif()
"""


def patch_cmake(root: Path) -> bool:
    path = root / "CMakeLists.txt"
    if not path.is_file():
        return False
    text = path.read_text(encoding="utf-8")
    if OLD_CMAKE_BLOCK not in text:
        return False
    path.write_text(text.replace(OLD_CMAKE_BLOCK, NEW_CMAKE_BLOCK), encoding="utf-8")
    return True


def patch_object(data: bytearray, base: int) -> int:
    """Patch relocation types inside one ELF object stored at `base`."""
    if data[base:base + 4] != b"\x7fELF":
        return 0
    if data[base + 4] != 1 or data[base + 5] != 1:  # 32-bit, little endian
        return 0

    e_shoff = struct.unpack_from("<I", data, base + 0x20)[0]
    e_shentsize = struct.unpack_from("<H", data, base + 0x2E)[0]
    e_shnum = struct.unpack_from("<H", data, base + 0x30)[0]

    patched = 0
    for index in range(e_shnum):
        sh = base + e_shoff + index * e_shentsize
        sh_type = struct.unpack_from("<I", data, sh + 4)[0]
        sh_offset = struct.unpack_from("<I", data, sh + 16)[0]
        sh_size = struct.unpack_from("<I", data, sh + 20)[0]
        if sh_type == SHT_RELA:
            entry_size = 12
        elif sh_type == SHT_REL:
            entry_size = 8
        else:
            continue
        for offset in range(0, sh_size, entry_size):
            entry = base + sh_offset + offset
            info = struct.unpack_from("<I", data, entry + 4)[0]
            if (info & 0xFF) == OLD_TYPE:
                struct.pack_into("<I", data, entry + 4, (info & ~0xFF) | NEW_TYPE)
                patched += 1
    return patched


def patch_archive(path: Path) -> int:
    data = bytearray(path.read_bytes())
    if data[:8] != b"!<arch>\n":
        return 0

    patched = 0
    offset = 8
    while offset + 60 <= len(data):
        header = data[offset:offset + 60]
        if header[58:60] != bytes([0x60, 0x0A]):
            break
        size = int(header[48:58].decode("ascii").strip() or "0")
        body = offset + 60
        name = header[:16].decode("ascii", "replace").strip()
        if name not in {"/", "//"} and body + 4 <= len(data):
            patched += patch_object(data, body)
        offset = body + size + (size & 1)

    if patched:
        path.write_bytes(data)
    return patched


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__)
        return 2

    root = Path(sys.argv[1])
    if not root.is_dir():
        print(f"not a directory: {root}")
        return 2

    if patch_cmake(root):
        print("patched esp-sr CMakeLists.txt (enable less_v3 on ESP-IDF 6.x)")

    total = 0
    lib_dir = root / "lib" / "esp32p4_less_v3"
    for archive in sorted(lib_dir.glob("*.a")):
        count = patch_archive(archive)
        if count:
            print(f"patched {count:4d} relocation(s) in {archive.name}")
        total += count
    print(f"total: {total} relocation(s)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
