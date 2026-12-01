#!/usr/bin/env python3
"""Packs the folder dcdata extracted into data.zip for the PS Vita build.

The data comes to more than 4 GiB, which "dcdata pack" refuses, so this writes a ZIP64 archive with
no compression (the Vita reads stored entries straight from the file).

    python3 pack_data_zip.py <extracted folder> data.zip
"""
import os
import sys
import zipfile


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    source, archive = sys.argv[1], sys.argv[2]
    files = []
    for root, folders, names in os.walk(source):
        folders.sort()
        for name in sorted(names):
            files.append(os.path.relpath(os.path.join(root, name), source).replace(os.sep, "/"))
    if not files:
        sys.exit(f"no files in {source}")
    with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_STORED, allowZip64=True) as packed:
        for count, relative in enumerate(files, 1):
            packed.write(os.path.join(source, relative), relative)
            if count % 4000 == 0 or count == len(files):
                print(f"  {count} of {len(files)} files")
    print(f"wrote {archive}: {len(files)} files, {os.path.getsize(archive) / 2**30:.2f} GB")


if __name__ == "__main__":
    main()
