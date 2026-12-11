import argparse
import json
import re
import struct
import sys
import zipfile
import zlib
from pathlib import Path
from tempfile import TemporaryDirectory

VALUE_PATTERN = re.compile(r'^\s*inline\s+constexpr\s+std::string_view\s+(Name|Author|Description|Version)\s*=\s*"((?:\\.|[^"\\])*)";\s*$')
REQUIRED_VALUES = ("Name", "Author", "Description", "Version")


def parse_version(path: Path) -> dict[str, str]:
    values: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        match = VALUE_PATTERN.match(line)
        if match:
            values[match.group(1)] = bytes(match.group(2), "utf-8").decode("unicode_escape")
    missing = [name for name in REQUIRED_VALUES if not values.get(name)]
    if missing:
        raise ValueError("Missing version metadata: " + ", ".join(missing))
    return values


def make_icon(size: int = 128) -> bytes:
    """Simple generated PNG icon (two key squares), no image library needed."""
    def inside(x: int, y: int, x0: int, y0: int, s: int) -> bool:
        return x0 <= x < x0 + s and y0 <= y < y0 + s

    rows = []
    for y in range(size):
        row = bytearray([0])
        for x in range(size):
            if inside(x, y, 16, 40, 44):
                pixel = (88, 166, 255, 255)
            elif inside(x, y, 68, 40, 44):
                pixel = (255, 166, 64, 255)
            else:
                pixel = (30, 34, 46, 255)
            row += bytes(pixel)
        rows.append(bytes(row))
    raw = b"".join(rows)

    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(raw, 9))
        + chunk(b"IEND", b"")
    )


def build_manifest(values: dict[str, str], entry: str) -> dict[str, object]:
    name = values["Name"]
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]*", name):
        raise ValueError(f"Invalid mod folder name: {name}")
    return {
        "type": "preload-native",
        "name": name,
        "author": values["Author"],
        "description": values["Description"],
        "version": values["Version"],
        "minecraft_versions": ["1.26.7x.x"],
        "entry": entry,
        "icon": "icon.png",
        "overwrite_files": ["icon.png"],
        "overwrite_folders": [],
    }


def write_package(library: Path, version_header: Path, output: Path) -> None:
    for path in (library, version_header):
        if not path.is_file():
            raise FileNotFoundError(f"Package input not found: {path}")

    manifest = build_manifest(parse_version(version_header), library.name)
    manifest_text = json.dumps(manifest, indent=2, ensure_ascii=False) + "\n"
    icon_bytes = make_icon()
    expected = {"manifest.json", library.name, "icon.png"}

    output.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(dir=output.parent) as temp_dir:
        temporary = Path(temp_dir) / output.name
        with zipfile.ZipFile(temporary, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
            archive.writestr("manifest.json", manifest_text)
            archive.writestr("icon.png", icon_bytes)
            archive.write(library, library.name)

        with zipfile.ZipFile(temporary) as archive:
            if set(archive.namelist()) != expected:
                raise RuntimeError("Unexpected package entries")
            if json.loads(archive.read("manifest.json")) != manifest:
                raise RuntimeError("Manifest verification failed")
            if archive.getinfo(library.name).file_size != library.stat().st_size:
                raise RuntimeError("Package verification failed for library")
            invalid = archive.testzip()
            if invalid is not None:
                raise RuntimeError(f"Package verification failed for {invalid}")

        temporary.replace(output)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--library", required=True, type=Path)
    parser.add_argument("--version-header", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    try:
        write_package(args.library.resolve(), args.version_header.resolve(), args.output.resolve())
    except Exception as error:
        print(error, file=sys.stderr)
        return 1
    print(args.output.resolve())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

