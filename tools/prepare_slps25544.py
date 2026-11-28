"""Extract the original binary folder from the local SLPS_255.44 CHS ISO."""
from pathlib import Path
import argparse
import hashlib
import os
import stat
import struct
import tempfile
import zlib


SECTOR = 2048
MISSING = 0xFFFFFFFF
ARCHIVE_PREFIX = 2711576576
ARCHIVE_SIZE = 2731259904
TABLE_SIZE = 276590
TABLE_CRC = 0xD9294C49
ELF_SIZE = 2576344
ELF_SHA256 = "207f6dce9689888f09e5b735732f124285870708dd880f460e6c54f5f3535b36"
JP_COUNT = 7324


def read_jp_table(data):
    if zlib.crc32(data) != TABLE_CRC:
        raise ValueError("Unexpected SLPS_255.44 file table")
    header = struct.unpack_from("<12I", data)
    assert header[:4] == (0x46484400, 100, len(data), JP_COUNT)
    _, _, _, count, sizes, labels, stored, names, sectors, _, _, _ = header
    def words(offset):
        return struct.unpack_from(f"<{count}I", data, offset)
    def string(offset):
        return data[offset:data.index(0, offset)].decode("ascii")
    return [
        (string(folder), string(name), size, label, cmp, sector)
        for (folder, name), size, label, cmp, sector in zip(
            struct.iter_unpack("<2I", data[names:names + count * 8]),
            words(sizes), data[labels:labels + count], words(stored), words(sectors)
        )
    ]


def read_iso(stream, offset, size):
    stream.seek(offset)
    data = stream.read(size)
    if len(data) != size:
        raise ValueError(f"Truncated ISO at offset {offset}")
    return data


def iso_root(stream):
    pvd = read_iso(stream, 16 * SECTOR, SECTOR)
    if pvd[:7] != b"\x01CD001\x01":
        raise ValueError("Expected a 2048-byte-sector ISO")
    root, length = struct.unpack_from("<I4xI", pvd, 158)
    if not 0 < length <= 1024 * 1024:
        raise ValueError("Invalid ISO root directory size")
    data = read_iso(stream, root * SECTOR, length)
    entries = {}
    offset = 0
    while offset < len(data):
        size = data[offset]
        if size == 0:
            offset = (offset // SECTOR + 1) * SECTOR
            continue
        record = data[offset:offset + size]
        if len(record) < 34 or 33 + record[32] > len(record):
            raise ValueError("Invalid ISO root directory entry")
        name = record[33:33 + record[32]].split(b";", 1)[0]
        if not (record[25] & 2):
            entries[name.upper()] = struct.unpack_from("<I4xI", record, 2)
        offset += size
    return entries


def iso_member_offset(root, name, expected_size):
    lba, size = root.get(name, (0, 0))
    if lba == 0 or size != expected_size:
        raise ValueError(f"Unexpected ISO entry for {name.decode('ascii')}")
    return lba * SECTOR


def restore_archive(disc, root, dest, entries):
    base = iso_member_offset(root, b"IMG_BD.BIN", ARCHIVE_PREFIX)
    if base + ARCHIVE_SIZE > os.fstat(disc.fileno()).st_size:
        raise ValueError("ISO is missing the archive's appended resources")

    recovered = 0
    magic = {".tm2": b"TIM2", ".phf": b"phf\0", ".pk4": b"PK4\0"}
    for _, name, raw_size, _, encoded, sector in entries:
        offset = sector * SECTOR
        if raw_size == MISSING or offset < ARCHIVE_PREFIX:
            continue
        expected = magic.get(Path(name).suffix.lower())
        if (raw_size != encoded >> 1 or encoded & 1 or offset + raw_size > ARCHIVE_SIZE
                or expected is None or read_iso(disc, base + offset, 4) != expected):
            raise ValueError(f"Invalid appended resource {name}")
        recovered += 1
    if recovered != 95:
        raise ValueError(f"Expected 95 appended resources, found {recovered}")

    # The ISO directory gives the prefix length. The original catalog also
    # references data after that extent on this pressing.
    prefix_hash = hashlib.sha256()
    with dest.open("xb") as target:
        for offset in range(0, ARCHIVE_PREFIX, 8 * 1024 * 1024):
            length = min(8 * 1024 * 1024, ARCHIVE_PREFIX - offset)
            chunk = read_iso(disc, base + offset, length)
            prefix_hash.update(chunk)
            target.write(chunk)
        tail = read_iso(disc, base + ARCHIVE_PREFIX, ARCHIVE_SIZE - ARCHIVE_PREFIX)
        target.write(tail)
    print(f"IMG_BD.BIN: {ARCHIVE_SIZE} bytes, {recovered} restored entries")
    print(f"Original archive SHA-256: {prefix_hash.hexdigest()}")
    print(f"Appended archive SHA-256: {hashlib.sha256(tail).hexdigest()}")


def prepare(iso, output):
    with iso.open("rb") as disc:
        root = iso_root(disc)
        table_offset = iso_member_offset(root, b"ZERO3.FHD", TABLE_SIZE)
        table = read_iso(disc, table_offset, TABLE_SIZE)
        entries = read_jp_table(table)
        elf_offset = iso_member_offset(root, b"SLPS_255.44", ELF_SIZE)
        elf = read_iso(disc, elf_offset, ELF_SIZE)
        if hashlib.sha256(elf).hexdigest() != ELF_SHA256:
            raise ValueError("Unexpected SLPS_255.44 executable")

        restore_archive(disc, root, output / "IMG_BD.BIN", entries)
        (output / "SLPS_255.44").write_bytes(elf)
        for name in (b"SYSTEM.CNF", b"IOPRP300.IMG", b"ZEROIRX.HIL", b"ZEROIRX.DIL"):
            lba, size = root.get(name, (0, 0))
            if not lba or not 0 < size <= 1024 * 1024:
                raise ValueError(f"Missing or invalid disc file {name.decode('ascii')}")
            (output / name.decode("ascii")).write_bytes(read_iso(disc, lba * SECTOR, size))
        (output / "ZERO3.FHD").write_bytes(table)


def prepare_output(iso, output):
    try:
        existing = output.lstat()
    except FileNotFoundError:
        output.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=".reipan-data-", dir=output.parent) as work:
            staged = Path(work) / "data"
            staged.mkdir()
            prepare(iso, staged)
            if output.exists() or output.is_symlink():
                raise FileExistsError(output)
            staged.rename(output)
        return

    is_reparse_point = getattr(existing, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
    if not stat.S_ISDIR(existing.st_mode) or is_reparse_point or any(output.iterdir()):
        raise ValueError(f"Expected an empty, ordinary output directory: {output}")

    # The installer can grant access to binary without granting access to its
    # parent in Program Files. Stage inside binary when it already exists.
    with tempfile.TemporaryDirectory(prefix=".reipan-data-", dir=output) as work:
        staged = Path(work)
        prepare(iso, staged)
        if set(output.iterdir()) != {staged}:
            raise FileExistsError(f"Output is no longer empty: {output}")

        # Publish the file table last so the port cannot discover a partial import.
        items = sorted(staged.iterdir(), key=lambda path: path.name == "ZERO3.FHD")
        published = []
        try:
            for item in items:
                destination = output / item.name
                if destination.exists() or destination.is_symlink():
                    raise FileExistsError(destination)
                item.rename(destination)
                published.append((destination, item))
        except OSError:
            for destination, item in reversed(published):
                destination.rename(item)
            raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", type=Path, help="Supported SLPS_255.44 ISO")
    parser.add_argument("output", type=Path, help="New or empty binary directory")
    args = parser.parse_args()
    if not __debug__:
        parser.error("Run without Python's -O option to retain format checks")
    output = args.output.absolute()
    try:
        prepare_output(args.iso, output)
    except (OSError, ValueError, AssertionError, struct.error) as error:
        parser.exit(1, f"Data preparation failed: {error or 'unexpected catalog layout'}\n")
    print(f"Prepared game data: {output}")


if __name__ == "__main__":
    main()
