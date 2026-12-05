# SPDX-License-Identifier: GPL-3.0-or-later
"""Read files from Xbox / Xbox 360 disc images (XDVDFS) or extracted disc folders.

Shared by tools/import_soundtrack.py and tools/import_doa4_voices.py.
"""
import os
import struct
import threading

SECTOR = 2048

# Where the game partition starts: a trimmed image, then Xbox (XGD1) and
# Xbox 360 (XGD2, XGD3) full images.
PARTITIONS = (0, 0x18300000, 0xFD90000, 0x2080000)
MAGIC = b"MICROSOFT*XBOX*MEDIA"


class Xdvdfs:
    """Reads files from an Xbox or Xbox 360 disc image without extracting it."""

    def __init__(self, path):
        self.file = open(path, "rb")
        self._lock = threading.Lock()
        self._dirs = {}
        self.base = None
        for base in PARTITIONS:
            self.file.seek(base + 32 * SECTOR)
            head = self.file.read(28)
            if head[:20] == MAGIC:
                self.base = base
                self.root = struct.unpack_from("<II", head, 20)
                break
        if self.base is None:
            self.file.close()
            raise ValueError(f"{path} is not an Xbox or Xbox 360 disc image")

    def close(self):
        self.file.close()

    def _read(self, sector, size, offset=0):
        with self._lock:
            self.file.seek(self.base + sector * SECTOR + offset)
            return self.file.read(size)

    def _entries(self, sector, size):
        """{lower-case name: (sector, size, is_directory, name)} of one directory."""
        key = (sector, size)
        cached = self._dirs.get(key)
        if cached is not None:
            return cached
        data = self._read(sector, size)
        out, pending, seen = {}, [0], set()
        while pending:
            at = pending.pop()
            if at in seen or at + 14 > len(data):
                continue
            seen.add(at)
            left, right, start, length, attributes, name_length = struct.unpack_from("<HHIIBB", data, at)
            if left == 0xFFFF and right == 0xFFFF:
                continue  # padding
            name = data[at + 14:at + 14 + name_length].decode("latin-1")
            out[name.lower()] = (start, length, bool(attributes & 0x10), name)
            for child in (left, right):
                if child not in (0, 0xFFFF):
                    pending.append(child * 4)
        self._dirs[key] = out
        return out

    def find(self, path):
        """(sector, size) of a file by its path from the root, any case; None if absent."""
        sector, size = self.root
        parts = [p for p in path.replace("\\", "/").split("/") if p]
        for i, part in enumerate(parts):
            entry = self._entries(sector, size).get(part.lower())
            if entry is None or entry[2] != (i + 1 < len(parts)):
                return None
            sector, size = entry[0], entry[1]
        return sector, size

    def read(self, path):
        found = self.find(path)
        return None if found is None else self._read(*found)

    def read_at(self, path, offset, length):
        found = self.find(path)
        if found is None or offset < 0 or offset > found[1]:
            return None
        return self._read(found[0], min(length, found[1] - offset), offset)

    def list(self, path):
        """A folder's file names, in any case; empty if it is not there."""
        sector, size = self.root
        for part in [p for p in path.replace("\\", "/").split("/") if p]:
            entry = self._entries(sector, size).get(part.lower())
            if entry is None or not entry[2]:
                return []
            sector, size = entry[0], entry[1]
        return sorted((name for _start, _length, is_dir, name in self._entries(sector, size).values()
                       if not is_dir), key=str.lower)


class Folder:
    """The same reads from an extracted disc folder."""

    def __init__(self, path):
        self.path = path

    def close(self):
        pass

    def _resolve(self, path):
        here = self.path
        for part in [p for p in path.replace("\\", "/").split("/") if p]:
            try:
                names = {n.lower(): n for n in os.listdir(here)}
            except OSError:
                return None
            if part.lower() not in names:
                return None
            here = os.path.join(here, names[part.lower()])
        return here

    def find(self, path):
        found = self._resolve(path)
        return None if found is None or not os.path.isfile(found) else (0, os.path.getsize(found))

    def read(self, path):
        found = self._resolve(path)
        if found is None or not os.path.isfile(found):
            return None
        with open(found, "rb") as file:
            return file.read()

    def read_at(self, path, offset, length):
        found = self._resolve(path)
        if found is None or not os.path.isfile(found) or offset < 0:
            return None
        with open(found, "rb") as file:
            file.seek(offset)
            return file.read(length)

    def list(self, path):
        """A folder's file names; empty if it is not there."""
        here = self._resolve(path)
        if here is None or not os.path.isdir(here):
            return []
        return sorted((name for name in os.listdir(here)
                       if os.path.isfile(os.path.join(here, name))), key=str.lower)


def disc_root(folder):
    """The folder the game's paths start from. A DOA2U extraction's DOA2 (or DOA1) folder is one
    below it, and the bgm.afs in it is DOA2U's own music, not DOA3's."""
    folder = os.path.abspath(folder)
    if os.path.basename(folder).lower() in ("doa1", "doa2"):
        return os.path.dirname(folder)
    return folder


def open_source(path):
    if os.path.isdir(path):
        return Folder(disc_root(path))
    if os.path.isfile(path) and os.path.basename(path).lower() in ("bgm.afs", "bgm_stream.xwb", "snd.afs"):
        return Folder(disc_root(os.path.dirname(os.path.abspath(path))))
    return Xdvdfs(path)


def detect(source):
    """doa3, doa4, doa2u, doaxbv or None, from the files on the disc."""
    if source.find("SOUND/bgm_stream.xwb") and source.find("snd.afs"):
        return "doa4"
    if source.find("DOA2/bgm.afs"):
        return "doa2u"
    # DOAXBV ships voice.afs too, so it goes first, on the one file DOA3 lacks.
    if source.find("bgm.afs") and source.find("xtalkamp.bin"):
        return "doaxbv"
    # Neither DOA3 disc has DOAXBV's datahdd.afs: with it and no xtalkamp.bin the
    # disc could be either, so it is refused rather than filed under the wrong album.
    if source.find("bgm.afs") and source.find("voice.afs") and not source.find("datahdd.afs"):
        return "doa3"
    return None
