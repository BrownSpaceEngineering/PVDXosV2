"""File IDs for error codes (src/misc/errors/error_log.h).

Every .c file under src/ except src/libraries/, sorted by path, numbered from 0. Build flags never change the list, so
a commit alone fixes each file's ID.

    python3 scripts/file_ids.py <build dir> <out .mk>   writes `<build dir>/<file>.o: FILE_ID := <id>` lines for make,
                                                        only touching the file when it changes
"""

import os
import sys

SRC_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src")
UNKNOWN_ID = 0xFF


def source_files(src_dir=SRC_DIR):
    """Paths of the numbered .c files, relative to src_dir; a file's ID is its index."""
    files = []
    for root, dirs, names in os.walk(src_dir):
        rel_root = os.path.relpath(root, src_dir)
        if rel_root == "libraries":
            dirs.clear()
            continue
        files += [os.path.normpath(os.path.join(rel_root, n)) for n in names if n.endswith(".c")]
    files.sort()
    if len(files) >= UNKNOWN_ID:
        sys.exit(f"file_ids.py: {len(files)} source files, but file IDs are 8 bits and {UNKNOWN_ID:#x} means unknown")
    return files


def write_if_changed(path, text):
    try:
        with open(path, encoding="utf-8") as f:
            if f.read() == text:
                return
    except FileNotFoundError:
        pass
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    build_dir, out = sys.argv[1:]
    rules = (f"{build_dir}/{os.path.splitext(path)[0]}.o: FILE_ID := {i}\n" for i, path in enumerate(source_files()))
    write_if_changed(out, "".join(rules))


if __name__ == "__main__":
    main()
