"""Decodes OS error codes from telemetry (src/misc/errors/error_log.h) into file:line.

Run from a checkout of the commit that flew: file IDs and line numbers are only meaningful there.

    python3 scripts/decode_os_error.py 0x8312002A 0x0048011C     decode codes
    python3 scripts/decode_os_error.py --section <88 hex chars>  decode the downlink's 44-byte OS errors section
"""

import argparse
import os
import re
import struct

from file_ids import SRC_DIR, UNKNOWN_ID, source_files

LOG_LENGTH = 4
BOOTS_AGO_SHIFT = 29


def status_names(src_dir=SRC_DIR):
    """status_t's names, indexed by value, parsed from globals.h."""
    with open(os.path.join(src_dir, "globals.h"), encoding="utf-8") as f:
        body = re.search(r"typedef enum \{(.*?)\} status_t;", f.read(), re.S).group(1)
    body = re.sub(r"//.*", "", body)
    return [name.split("=")[0].strip() for name in body.split(",") if name.strip()]


def decode(code, files, statuses, src_dir=SRC_DIR):
    """One line describing code."""
    if code == 0:
        return "(empty)"
    level = "FATAL" if code >> 31 else "WARNING"
    detail, file_id, line = (code >> 24) & 0x7F, (code >> 16) & 0xFF, code & 0xFFFF
    status = "" if detail == 0 else f" [{statuses[detail] if detail < len(statuses) else detail}]"
    if file_id == UNKNOWN_ID or file_id >= len(files):
        return f"{level}{status} unknown file (ID {file_id:#x}), line {line}"
    path = files[file_id]
    with open(os.path.join(src_dir, path), encoding="utf-8", errors="replace") as f:
        lines = f.read().splitlines()
    source = lines[line - 1].strip() if 0 < line <= len(lines) else "(line out of range)"
    return f"{level}{status} {path}:{line}  {source}"


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("codes", nargs="*", help="error codes (hex or decimal)")
    parser.add_argument("--section", help="the downlink's OS errors section as hex: codes[4], times[4], counts[4], total")
    args = parser.parse_args()

    files, statuses = source_files(), status_names()
    if args.section:
        values = struct.unpack(f">{LOG_LENGTH}I{LOG_LENGTH}I{LOG_LENGTH}HI", bytes.fromhex(args.section))
        codes, times, counts = (values[i * LOG_LENGTH : (i + 1) * LOG_LENGTH] for i in range(3))
        for code, time, count in zip(codes, times, counts):
            if code:
                boots, seconds = time >> BOOTS_AGO_SHIFT, time & ((1 << BOOTS_AGO_SHIFT) - 1)
                when = f"{boots} boots ago, t+{seconds}s"
                print(f"{when:<24} x{count:<6} {decode(code, files, statuses)}")
        print(f"total since cleared: {values[-1]}")
    for code in args.codes:
        print(decode(int(code, 0), files, statuses))
    if not args.section and not args.codes:
        parser.print_help()


if __name__ == "__main__":
    main()
