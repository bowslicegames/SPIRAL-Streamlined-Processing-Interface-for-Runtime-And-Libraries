#!/usr/bin/env python3
"""Pack a directory tree into a deterministic POSIX ustar initrd."""
import os
import sys
import tarfile


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    root, out = sys.argv[1], sys.argv[2]

    with tarfile.open(out, "w", format=tarfile.USTAR_FORMAT) as tf:
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames.sort()
            filenames.sort()
            for name in filenames:
                full = os.path.join(dirpath, name)
                rel = os.path.relpath(full, root).replace(os.sep, "/")
                info = tf.gettarinfo(full, arcname=rel)
                info.uid = info.gid = 0
                info.uname = info.gname = "root"
                info.mtime = 1700000000
                # The initrd is a curated OS image: executable trees get 0755,
                # everything else (docs, config) is a plain 0644 file.
                info.mode = 0o755 if rel.startswith(("bin/", "apps/")) else 0o644
                with open(full, "rb") as f:
                    tf.addfile(info, f)
    return 0


if __name__ == "__main__":
    sys.exit(main())
