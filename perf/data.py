#!/usr/bin/env python3
"""Create and verify fully written, deterministic benchmark files."""
import argparse
import os
from pathlib import Path

FILES = 16
BLOCK = 4096
MIB = 1024 * 1024


def pattern(index):
    return bytes(1 + ((pos * 13 + index * 17) % 251) for pos in range(BLOCK))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("command", choices=["prepare", "verify"])
    parser.add_argument("directory", type=Path)
    parser.add_argument("--file-mib", type=int, default=256,
                        help="size of each file (default: 256 MiB)")
    args = parser.parse_args()
    if args.file_mib < 1:
        parser.error("--file-mib must be positive")
    size = args.file_mib * MIB
    if args.command == "prepare":
        args.directory.mkdir(parents=True, exist_ok=True)
    paths = [args.directory / f"file{i:02d}.bin" for i in range(FILES)]
    if args.command == "prepare":
        existing = [str(path) for path in paths if path.exists()]
        if existing:
            parser.error(f"refusing to overwrite existing files: {existing}")
    for index, path in enumerate(paths):
        block = pattern(index)
        chunk = block * (MIB // BLOCK)
        if args.command == "prepare":
            # Exclusive create prevents accidental truncation or races.
            with path.open("xb") as output:
                for _ in range(args.file_mib):
                    output.write(chunk)
                output.flush()
                os.fsync(output.fileno())
        else:
            if path.stat().st_size != size:
                raise ValueError(f"wrong size: {path}")
            with path.open("rb") as source:
                for _ in range(args.file_mib):
                    if source.read(MIB) != chunk:
                        raise ValueError(f"data mismatch: {path}")
        print(f"{args.command}: {path} {size} bytes", flush=True)
    if args.command == "prepare":
        fd = os.open(args.directory, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)


if __name__ == "__main__":
    main()
