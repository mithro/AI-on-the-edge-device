"""Small FAT16/FAT32 + MBR library for building and reading AI-on-the-Edge card images.

Only what tools/sdcard needs:

* FatBuilder: lays out a fresh FAT16 or FAT32 volume in memory (directories, small files with
  contents, and large preallocated zero-filled files) and renders it as a list of writes plus
  a list of zero ranges. Clusters are handed out strictly in order on an empty volume, so
  every file is one contiguous cluster run.
* FatVolume: reads a FAT16/FAT32 volume from a file-like object at a byte offset (an image
  file or a block device opened read only), walks directories (long names included),
  follows cluster chains and reports whether a file is contiguous.
* MBR helpers: build_mbr() / parse_mbr().

Sector size is always 512 bytes.
"""

import array
import re
import struct
import time

SECTOR = 512
MIB = 1024 * 1024

# FatFS (ESP-IDF, R0.15) decides the FAT type purely from the cluster count:
# FAT32 if count > 65525, FAT16 if 4085 < count <= 65525.
MAX_FAT12 = 0xFF5      # 4085
MAX_FAT16 = 0xFFF5     # 65525
MAX_FAT32 = 0x0FFFFFF5

ATTR_READ_ONLY = 0x01
ATTR_HIDDEN = 0x02
ATTR_SYSTEM = 0x04
ATTR_VOLUME_ID = 0x08
ATTR_DIRECTORY = 0x10
ATTR_ARCHIVE = 0x20
ATTR_LFN = 0x0F

NT_LOWER_BASE = 0x08
NT_LOWER_EXT = 0x10

SFN_CHARS = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-~!#$%&'()@^`{}")
# Characters FAT (and Windows) never allow in a long name, besides control characters.
LFN_BAD_CHARS = set('"*/:<>?\\|')

PAD_NAME = "ALIGNPAD.SYS"


class FatError(Exception):
    pass


# ---------------------------------------------------------------------------------------------
# Sizes

_SIZE_RE = re.compile(r"^\s*([0-9]+(?:\.[0-9]+)?)\s*([A-Za-z]*)\s*$")
_UNITS = {
    "": 1, "b": 1,
    "k": 1024, "kib": 1024, "kb": 1000,
    "m": MIB, "mib": MIB, "mb": 1000 ** 2,
    "g": 1024 ** 3, "gib": 1024 ** 3, "gb": 1000 ** 3,
    "t": 1024 ** 4, "tib": 1024 ** 4, "tb": 1000 ** 4,
}


def parse_size(text):
    """Parse '4MiB', '16K', '2GB' (decimal), '2G' (binary) or a plain byte count."""
    m = _SIZE_RE.match(str(text))
    if not m or m.group(2).lower() not in _UNITS:
        raise ValueError("bad size %r (use e.g. 4MiB, 16KiB, 2GB, 2GiB or bytes)" % (text,))
    value = float(m.group(1)) * _UNITS[m.group(2).lower()]
    if value != int(value):
        raise ValueError("size %r is not a whole number of bytes" % (text,))
    return int(value)


def fmt_size(n):
    """Human readable binary size, e.g. '4 MiB', '1.82 GiB'."""
    for unit, div in (("GiB", 1024 ** 3), ("MiB", MIB), ("KiB", 1024)):
        if n >= div:
            return ("%.2f" % (n / div)).rstrip("0").rstrip(".") + " " + unit
    return "%d B" % n


def ceil_div(a, b):
    return -(-a // b)


def align_up(a, b):
    return ceil_div(a, b) * b


# ---------------------------------------------------------------------------------------------
# Short and long names

def lfn_checksum(sfn11):
    s = 0
    for c in sfn11:
        s = (((s & 1) << 7) + (s >> 1) + c) & 0xFF
    return s


def plain_sfn(name):
    """Return (sfn11 bytes, nt_flags) if `name` can be stored as a plain 8.3 entry, else None.

    Lower-case names are stored upper case with the Windows NT lower-case flags, which FatFS,
    Linux and Windows all honour, so 'slot_00.txt' and '012345.jpg' need no long-name entries.
    """
    if name in (".", ".."):
        return None
    if name.count(".") > 1:
        return None
    base, _, ext = name.partition(".")
    if not (1 <= len(base) <= 8) or len(ext) > 3 or (name.endswith(".") and not ext):
        return None
    flags = 0
    parts = []
    for part, flag in ((base, NT_LOWER_BASE), (ext, NT_LOWER_EXT)):
        letters = [c for c in part if c.isalpha()]
        if letters and all(c.islower() for c in letters):
            flags |= flag
        elif letters and not all(c.isupper() for c in letters):
            return None  # mixed case needs a long name
        up = part.upper()
        if any(c not in SFN_CHARS for c in up):
            return None
        parts.append(up)
    sfn = (parts[0].ljust(8) + parts[1].ljust(3)).encode("ascii")
    return sfn, flags


def check_name(name):
    """Raise FatError unless `name` is a valid FAT long name (one path component)."""
    if name in ("", ".", ".."):
        raise FatError("bad file name %r" % name)
    bad = sorted(set(c for c in name if c in LFN_BAD_CHARS or ord(c) < 0x20 or ord(c) == 0x7F))
    if bad:
        raise FatError("file name %r has characters FAT does not allow: %s"
                       % (name, " ".join(repr(c) for c in bad)))
    if name[-1] in ". ":
        raise FatError("file name %r ends in a dot or a space" % name)
    if len(name.encode("utf-16-le")) // 2 > 255:
        raise FatError("name too long: %r" % name)


def make_sfn_for_lfn(name, taken):
    """Generate a unique 8.3 alias ('BASIS~N.EXT') for a long name."""
    stripped = name.lstrip(".").replace(" ", "")
    if "." in stripped:
        base, ext = stripped.rsplit(".", 1)
    else:
        base, ext = stripped, ""
    base = base.replace(".", "")

    def clean(s):
        out = []
        for c in s.upper():
            out.append(c if c in SFN_CHARS else "_")
        return "".join(out)

    base, ext = clean(base) or "_", clean(ext)[:3]
    for n in range(1, 1000000):
        tail = "~%d" % n
        cand = (base[: 8 - len(tail)] + tail).ljust(8) + ext.ljust(3)
        b = cand.encode("ascii")
        if b not in taken:
            return b
    raise FatError("cannot make a short name for %r" % name)


def lfn_entries(name, sfn11):
    """Long-name directory entries (in on-disk order) for `name`."""
    units = name.encode("utf-16-le")
    chars = [units[i:i + 2] for i in range(0, len(units), 2)]
    if len(chars) > 255:
        raise FatError("name too long: %r" % name)
    if len(chars) % 13:
        chars.append(b"\x00\x00")
    while len(chars) % 13:
        chars.append(b"\xff\xff")
    csum = lfn_checksum(sfn11)
    n = len(chars) // 13
    out = []
    for seq in range(n, 0, -1):
        part = chars[(seq - 1) * 13: seq * 13]
        order = seq | (0x40 if seq == n else 0)
        e = bytearray(32)
        e[0] = order
        e[1:11] = b"".join(part[0:5])
        e[11] = ATTR_LFN
        e[12] = 0
        e[13] = csum
        e[14:26] = b"".join(part[5:11])
        e[26:28] = b"\x00\x00"
        e[28:32] = b"".join(part[11:13])
        out.append(bytes(e))
    return out


def fat_datetime(t):
    lt = time.localtime(t)
    year = max(lt.tm_year, 1980)
    d = ((year - 1980) << 9) | (lt.tm_mon << 5) | lt.tm_mday
    tm = (lt.tm_hour << 11) | (lt.tm_min << 5) | (lt.tm_sec // 2)
    return d, tm


def dir_entry(sfn11, attr, nt_flags, first_cluster, size, stamp):
    d, tm = fat_datetime(stamp)
    return struct.pack(
        "<11sBBBHHHHHHHI", sfn11, attr, nt_flags, 0, tm, d, d,
        (first_cluster >> 16) & 0xFFFF, tm, d, first_cluster & 0xFFFF, size)


# ---------------------------------------------------------------------------------------------
# MBR

def _chs(lba):
    heads, spt = 255, 63
    c = lba // (heads * spt)
    if c > 1023:
        return b"\xfe\xff\xff"
    h = (lba // spt) % heads
    s = lba % spt + 1
    return bytes([h, ((c >> 2) & 0xC0) | s, c & 0xFF])


def build_mbr(parts, disk_id):
    """parts: list of (type, first_lba, sector_count). Returns one 512-byte sector."""
    if len(parts) > 4:
        raise FatError("MBR holds at most 4 primary partitions")
    mbr = bytearray(SECTOR)
    struct.pack_into("<I", mbr, 440, disk_id & 0xFFFFFFFF)
    for i, (ptype, first, count) in enumerate(parts):
        e = struct.pack("<B3sB3sII", 0x00, _chs(first), ptype, _chs(first + count - 1),
                        first, count)
        mbr[446 + 16 * i: 446 + 16 * (i + 1)] = e
    mbr[510:512] = b"\x55\xaa"
    return bytes(mbr)


def parse_mbr(sector):
    """Returns (disk_id, [dict(index, type, first_lba, sector_count, status)])."""
    if len(sector) < 512 or sector[510:512] != b"\x55\xaa":
        raise FatError("no MBR signature (55 AA)")
    disk_id = struct.unpack_from("<I", sector, 440)[0]
    parts = []
    for i in range(4):
        status, _, ptype, _, first, count = struct.unpack_from("<B3sB3sII", sector, 446 + 16 * i)
        if ptype == 0 and count == 0:
            continue
        parts.append(dict(index=i + 1, type=ptype, first_lba=first, sector_count=count,
                          status=status))
    return disk_id, parts


# ---------------------------------------------------------------------------------------------
# Builder

class Node:
    def __init__(self, name, is_dir, parent=None):
        self.name = name
        self.is_dir = is_dir
        self.parent = parent
        self.children = []          # dirs only, in insertion order
        self.by_name = {}           # upper-case name -> Node
        self.data = None            # bytes for files with contents
        self.size = 0               # file size in bytes
        self.align = 0              # byte alignment of the first cluster (files)
        self.zero = True            # preallocated file must read as zero (else left as is)
        self.attr = None            # directory entry attribute (None: archive / directory)
        self.clusters = None        # explicit, possibly non-contiguous cluster list (pad file)
        self.first_cluster = 0
        self.nclusters = 0
        self.entries_count = 0      # dirs: number of 32-byte entries (incl. ., .., end not counted)

    def path(self):
        parts = []
        n = self
        while n.parent is not None:
            parts.append(n.name)
            n = n.parent
        return "/" + "/".join(reversed(parts))


class FatGeometry:
    """Boot-sector level layout of one FAT volume."""

    def __init__(self, fat_type, total_sectors, cluster_bytes, data_align_bytes=4 * MIB,
                 root_entries=512, hidden_sectors=0):
        if fat_type not in (16, 32):
            raise FatError("only FAT16 and FAT32 are supported")
        if cluster_bytes % SECTOR or cluster_bytes & (cluster_bytes - 1) or \
                not SECTOR <= cluster_bytes <= 64 * 1024:
            raise FatError("bad cluster size %d" % cluster_bytes)
        self.fat_type = fat_type
        self.total_sectors = total_sectors
        self.cluster_bytes = cluster_bytes
        self.spc = cluster_bytes // SECTOR
        self.num_fats = 2
        self.hidden_sectors = hidden_sectors
        self.root_entries = root_entries if fat_type == 16 else 0
        self.root_sectors = ceil_div(self.root_entries * 32, SECTOR)
        min_reserved = 1 if fat_type == 16 else 32
        align = max(data_align_bytes // SECTOR, 1)
        # Upper bound on clusters gives a FAT that is never too small.
        upper = (total_sectors - min_reserved - self.root_sectors) // self.spc
        entry = 2 if fat_type == 16 else 4
        self.fat_sectors = ceil_div((upper + 2) * entry, SECTOR)
        sys_sectors = min_reserved + self.num_fats * self.fat_sectors + self.root_sectors
        data_start = align_up(sys_sectors, align)
        self.reserved = min_reserved + (data_start - sys_sectors)
        if self.reserved > 0xFFFF:
            raise FatError("data alignment needs too many reserved sectors")
        self.fat_start = self.reserved
        self.root_start = self.fat_start + self.num_fats * self.fat_sectors  # FAT16 only
        self.data_start = data_start
        if data_start >= total_sectors:
            raise FatError("volume too small")
        self.clusters = (total_sectors - data_start) // self.spc
        if fat_type == 16 and not (MAX_FAT12 + 16 <= self.clusters <= MAX_FAT16 - 16):
            raise FatError("FAT16 needs 4101..65509 clusters, got %d" % self.clusters)
        if fat_type == 32 and not (MAX_FAT16 + 16 <= self.clusters <= MAX_FAT32 - 16):
            raise FatError("FAT32 needs at least 65541 clusters, got %d" % self.clusters)

    def cluster_offset(self, c):
        """Byte offset of cluster c from the start of the volume."""
        return (self.data_start + (c - 2) * self.spc) * SECTOR


def choose_cluster_bytes(fat_type, total_sectors, preferred, data_align_bytes=4 * MIB):
    """Largest power-of-two cluster size <= preferred that gives a valid volume of fat_type.

    Falls back to larger clusters (FAT16 on big volumes) if needed.
    """
    sizes = [SECTOR << i for i in range(8)]  # 512 B .. 64 KiB
    for cb in sorted((s for s in sizes if s <= preferred), reverse=True):
        try:
            FatGeometry(fat_type, total_sectors, cb, data_align_bytes)
            return cb
        except FatError:
            continue
    for cb in sorted(s for s in sizes if s > preferred):
        try:
            FatGeometry(fat_type, total_sectors, cb, data_align_bytes)
            return cb
        except FatError:
            continue
    raise FatError("no cluster size gives a valid FAT%d volume of %s"
                   % (fat_type, fmt_size(total_sectors * SECTOR)))


class FatBuilder:
    """Builds a fresh FAT volume. Use mkdir/add_file, then layout(), then render()."""

    def __init__(self, geometry, label, volume_id, stamp=None):
        self.geo = geometry
        self.label = label.upper()[:11]
        self.volume_id = volume_id & 0xFFFFFFFF
        self.stamp = time.time() if stamp is None else stamp
        self.root = Node("", True)
        self.files = []       # files in allocation order
        self.dirs = []        # all dirs except root, creation order
        self.next_cluster = 2
        self.laid_out = False
        self.pad = None       # hidden file that owns the clusters skipped for alignment
        self.pad_tail = 0

    def pad_alignment(self, tail_align=0, name=PAD_NAME):
        """Give every cluster skipped to align a file (and, with tail_align, the clusters from
        the end of the last file up to the next tail_align boundary) to one hidden, system,
        read-only file in the root directory, so a FAT driver never allocates them."""
        if self.laid_out:
            raise FatError("layout already done")
        check_name(name)
        if name.upper() in self.root.by_name:
            raise FatError("duplicate name %s" % name)
        node = Node(name, False, self.root)
        node.attr = ATTR_READ_ONLY | ATTR_HIDDEN | ATTR_SYSTEM | ATTR_ARCHIVE
        node.clusters = []
        node.zero = False
        self.root.children.append(node)
        self.root.by_name[name.upper()] = node
        self.pad = node
        self.pad_tail = tail_align
        return node

    # -- tree ------------------------------------------------------------------------------
    def _lookup_dir(self, path, create):
        node = self.root
        for part in [p for p in path.strip("/").split("/") if p]:
            child = node.by_name.get(part.upper())
            if child is None:
                if not create:
                    raise FatError("no directory %s" % path)
                check_name(part)
                child = Node(part, True, node)
                node.children.append(child)
                node.by_name[part.upper()] = child
                self.dirs.append(child)
            elif not child.is_dir:
                raise FatError("%s is a file" % child.path())
            node = child
        return node

    def mkdir(self, path):
        return self._lookup_dir(path, True)

    def add_file(self, path, data=None, size=None, align=0, zero=True):
        """Add a file with contents (data) or a preallocated file (size). A preallocated file
        is listed in render()'s zero ranges unless zero is False (then its old contents stay)."""
        if self.laid_out:
            raise FatError("layout already done")
        d, _, name = path.strip("/").rpartition("/")
        check_name(name)
        parent = self._lookup_dir(d, True)
        if name.upper() in parent.by_name:
            raise FatError("duplicate name %s" % path)
        node = Node(name, False, parent)
        if data is not None:
            node.data = bytes(data)
            node.size = len(node.data)
        else:
            node.size = int(size)
        if node.size > 0xFFFFFFFF:
            raise FatError("file too large for FAT: %s" % path)
        node.align = align
        node.zero = bool(zero)
        parent.children.append(node)
        parent.by_name[name.upper()] = node
        self.files.append(node)
        return node

    # -- names -----------------------------------------------------------------------------
    def _names(self, dnode):
        """[(child, sfn11, nt_flags, [lfn entries])] for a directory."""
        taken = set()
        plain = {}
        for c in dnode.children:
            p = plain_sfn(c.name)
            if p is not None:
                if p[0] in taken:
                    raise FatError("name clash in %s: %s" % (dnode.path(), c.name))
                taken.add(p[0])
                plain[id(c)] = p
        out = []
        for c in dnode.children:
            if id(c) in plain:
                sfn, flags = plain[id(c)]
                out.append((c, sfn, flags, []))
            else:
                sfn = make_sfn_for_lfn(c.name, taken)
                taken.add(sfn)
                out.append((c, sfn, 0, lfn_entries(c.name, sfn)))
        return out

    def _dir_entry_count(self, dnode):
        n = 0 if dnode is self.root else 2
        if dnode is self.root:
            n += 1  # volume label
        for _, _, _, lfn in self._names(dnode):
            n += 1 + len(lfn)
        return n

    # -- allocation ------------------------------------------------------------------------
    def _alloc(self, nclusters, align=0):
        cb = self.geo.cluster_bytes
        if align and align > cb:
            # Align relative to the volume start (partitions start on 4 MiB boundaries).
            while self.geo.cluster_offset(self.next_cluster) % align:
                if self.pad is not None and self.next_cluster - 2 < self.geo.clusters:
                    self.pad.clusters.append(self.next_cluster)
                self.next_cluster += 1
        first = self.next_cluster
        self.next_cluster += nclusters
        if self.next_cluster - 2 > self.geo.clusters:
            raise FatError("volume full: need cluster %d, have %d"
                           % (self.next_cluster - 1, self.geo.clusters + 1))
        return first

    def layout(self):
        g = self.geo
        cb = g.cluster_bytes
        if g.fat_type == 16:
            if self._dir_entry_count(self.root) > g.root_entries:
                raise FatError("too many entries in the FAT16 root directory")
        else:
            self.root.entries_count = self._dir_entry_count(self.root)
            self.root.nclusters = max(1, ceil_div((self.root.entries_count + 1) * 32, cb))
            self.root.first_cluster = self._alloc(self.root.nclusters)
        # Directories first (breadth first), so they sit together near the FAT.
        queue = [c for c in self.root.children if c.is_dir]
        while queue:
            d = queue.pop(0)
            d.entries_count = self._dir_entry_count(d)
            d.nclusters = max(1, ceil_div((d.entries_count + 1) * 32, cb))
            d.first_cluster = self._alloc(d.nclusters)
            queue.extend(c for c in d.children if c.is_dir)
        for f in self.files:
            f.nclusters = ceil_div(f.size, cb)
            f.first_cluster = self._alloc(f.nclusters, f.align) if f.nclusters else 0
        if self.pad is not None:
            if self.pad_tail > cb:
                end = g.clusters + 2
                while self.next_cluster < end and \
                        g.cluster_offset(self.next_cluster) % self.pad_tail:
                    self.pad.clusters.append(self.next_cluster)
                    self.next_cluster += 1
            self.pad.nclusters = len(self.pad.clusters)
            self.pad.size = self.pad.nclusters * cb
            self.pad.first_cluster = self.pad.clusters[0] if self.pad.clusters else 0
        self.laid_out = True

    @property
    def used_clusters(self):
        return self.next_cluster - 2

    @property
    def free_clusters(self):
        # Clusters skipped for alignment are free as well, unless the pad file owns them.
        used = sum(n.nclusters for n in self.files) + sum(d.nclusters for d in self.dirs)
        if self.pad is not None:
            used += self.pad.nclusters
        if self.geo.fat_type == 32:
            used += self.root.nclusters
        return self.geo.clusters - used

    # -- rendering -------------------------------------------------------------------------
    def _boot_sector(self):
        g = self.geo
        bs = bytearray(SECTOR)
        bs[0:3] = b"\xeb\x58\x90" if g.fat_type == 32 else b"\xeb\x3c\x90"
        bs[3:11] = b"MSWIN4.1"
        tot16 = g.total_sectors if (g.total_sectors < 0x10000 and g.fat_type == 16) else 0
        tot32 = 0 if tot16 else g.total_sectors
        struct.pack_into("<HBHBHHBHHHII", bs, 11, SECTOR, g.spc, g.reserved, g.num_fats,
                         g.root_entries, tot16, 0xF8,
                         g.fat_sectors if g.fat_type == 16 else 0,
                         63, 255, g.hidden_sectors, tot32)
        label = self.label.ljust(11).encode("ascii")
        if g.fat_type == 32:
            struct.pack_into("<IHHIHH12sBBBI11s8s", bs, 36, g.fat_sectors, 0, 0,
                             self.root.first_cluster, 1, 6, b"\0" * 12, 0x80, 0, 0x29,
                             self.volume_id, label, b"FAT32   ")
        else:
            struct.pack_into("<BBBI11s8s", bs, 36, 0x80, 0, 0x29, self.volume_id, label,
                             b"FAT16   ")
        bs[510:512] = b"\x55\xaa"
        return bytes(bs)

    def _fsinfo(self):
        fs = bytearray(SECTOR)
        struct.pack_into("<I", fs, 0, 0x41615252)
        # Next-free hint: FatFS treats it as the last allocated cluster and searches after it.
        struct.pack_into("<III", fs, 484, 0x61417272, self.free_clusters,
                         min(self.next_cluster - 1, self.geo.clusters + 1))
        struct.pack_into("<I", fs, 508, 0xAA550000)
        return bytes(fs)

    def _fat(self):
        g = self.geo
        n = g.clusters + 2
        if g.fat_type == 16:
            fat = array.array("H", bytes(2 * n))
            eoc = 0xFFFF
            fat[0], fat[1] = 0xFFF8, 0xFFFF
        else:
            fat = array.array("I", bytes(4 * n))
            eoc = 0x0FFFFFFF
            fat[0], fat[1] = 0x0FFFFFF8, 0x0FFFFFFF
        chains = list(self.dirs) + [f for f in self.files if f.nclusters]
        if g.fat_type == 32:
            chains.append(self.root)
        for node in chains:
            a, k = node.first_cluster, node.nclusters
            fat[a:a + k - 1] = array.array(fat.typecode, range(a + 1, a + k))
            fat[a + k - 1] = eoc
        if self.pad is not None and self.pad.clusters:
            cl = self.pad.clusters
            for x, y in zip(cl, cl[1:]):
                fat[x] = y
            fat[cl[-1]] = eoc
        if fat.itemsize != {16: 2, 32: 4}[g.fat_type]:
            raise FatError("unexpected array item size")
        raw = fat.tobytes() if struct.pack("=H", 1) == b"\x01\x00" else _swap(fat)
        return raw + bytes(g.fat_sectors * SECTOR - len(raw))

    def _dir_bytes(self, dnode):
        entries = []
        if dnode is self.root:
            entries.append(dir_entry(self.label.ljust(11).encode("ascii"), ATTR_VOLUME_ID, 0,
                                     0, 0, self.stamp))
        else:
            parent = dnode.parent
            pc = 0 if parent is self.root else parent.first_cluster
            entries.append(dir_entry(b".          ", ATTR_DIRECTORY, 0, dnode.first_cluster, 0,
                                     self.stamp))
            entries.append(dir_entry(b"..         ", ATTR_DIRECTORY, 0, pc, 0, self.stamp))
        for c, sfn, flags, lfn in self._names(dnode):
            entries.extend(lfn)
            attr = c.attr if c.attr is not None else \
                (ATTR_DIRECTORY if c.is_dir else ATTR_ARCHIVE)
            entries.append(dir_entry(sfn, attr, flags, c.first_cluster,
                                     0 if c.is_dir else c.size, self.stamp))
        return b"".join(entries)

    def render(self):
        """Returns (writes, zero_ranges): byte offsets relative to the volume start.

        writes: [(offset, bytes)] for all metadata and file contents.
        zero_ranges: [(offset, length)] that must read as zero: preallocated files and the
        unused part of the reserved area. On a fresh sparse image they need no write.
        Preallocated files added with zero=False and the pad file are in neither list.
        Writes inside the reserved area (offset < fat_start * SECTOR) are the boot sector,
        FSInfo and their backups.
        """
        if not self.laid_out:
            self.layout()
        g = self.geo
        writes = []
        zeros = []
        bs = self._boot_sector()
        writes.append((0, bs))
        if g.fat_type == 32:
            fsi = self._fsinfo()
            sig = bytes(510) + b"\x55\xaa"
            writes += [(SECTOR, fsi), (2 * SECTOR, sig),
                       (6 * SECTOR, bs), (7 * SECTOR, fsi), (8 * SECTOR, sig)]
            zeros += [(3 * SECTOR, 3 * SECTOR), (9 * SECTOR, (g.reserved - 9) * SECTOR)]
        else:
            zeros.append((SECTOR, (g.reserved - 1) * SECTOR))
        fat = self._fat()
        for i in range(g.num_fats):
            writes.append(((g.fat_start + i * g.fat_sectors) * SECTOR, fat))
        if g.fat_type == 16:
            root = self._dir_bytes(self.root)
            pad = bytes(g.root_sectors * SECTOR - len(root))
            writes.append((g.root_start * SECTOR, root + pad))
        dirs = list(self.dirs) + ([self.root] if g.fat_type == 32 else [])
        for d in dirs:
            raw = self._dir_bytes(d)
            span = d.nclusters * g.cluster_bytes
            writes.append((g.cluster_offset(d.first_cluster), raw + bytes(span - len(raw))))
        for f in self.files:
            if not f.nclusters:
                continue
            off = g.cluster_offset(f.first_cluster)
            span = f.nclusters * g.cluster_bytes
            if f.data is not None:
                writes.append((off, f.data + bytes(span - len(f.data))))
            elif f.zero:
                zeros.append((off, span))
        return writes, _merge_ranges(zeros)


def _swap(arr):
    a = array.array(arr.typecode, arr)
    a.byteswap()
    return a.tobytes()


def _merge_ranges(ranges):
    out = []
    for off, ln in sorted(r for r in ranges if r[1] > 0):
        if out and out[-1][0] + out[-1][1] == off:
            out[-1] = (out[-1][0], out[-1][1] + ln)
        else:
            out.append((off, ln))
    return out


# ---------------------------------------------------------------------------------------------
# Reader

class DirEntry:
    __slots__ = ("name", "short", "attr", "first_cluster", "size", "nt", "has_lfn")

    def __init__(self, name, short, attr, first_cluster, size, nt, has_lfn):
        self.name, self.short, self.attr = name, short, attr
        self.first_cluster, self.size, self.nt, self.has_lfn = first_cluster, size, nt, has_lfn

    @property
    def is_dir(self):
        return bool(self.attr & ATTR_DIRECTORY)

    def __repr__(self):
        return "DirEntry(%r, size=%d, cluster=%d)" % (self.name, self.size, self.first_cluster)


class FatVolume:
    """Read-only access to a FAT16/FAT32 volume at `offset` bytes inside `f`."""

    def __init__(self, f, offset=0, size=None):
        self.f = f
        self.offset = offset
        bs = self._read(0, SECTOR)
        if bs[510:512] != b"\x55\xaa":
            raise FatError("boot sector has no 55 AA signature")
        if bs[0] not in (0xEB, 0xE9, 0xE8):
            raise FatError("boot sector has no jump instruction")
        (self.bytes_per_sector, self.spc, self.reserved, self.num_fats, self.root_entries,
         tot16, self.media, fatsz16, _, _, self.hidden_sectors, tot32) = \
            struct.unpack_from("<HBHBHHBHHHII", bs, 11)
        if self.bytes_per_sector != SECTOR:
            raise FatError("sector size %d not supported" % self.bytes_per_sector)
        if self.spc == 0 or self.spc & (self.spc - 1):
            raise FatError("bad sectors per cluster %d" % self.spc)
        if self.num_fats not in (1, 2) or self.reserved == 0:
            raise FatError("bad BPB")
        self.total_sectors = tot16 or tot32
        if fatsz16:
            self.fat_sectors = fatsz16
            self.root_cluster = 0
            self.label = bs[43:54].decode("ascii", "replace").rstrip()
            self.fs_type_text = bs[54:62].decode("ascii", "replace").rstrip()
            self.volume_id = struct.unpack_from("<I", bs, 39)[0]
            self.fsinfo_sector = 0
            self.backup_boot = 0
        else:
            (self.fat_sectors, _, _, self.root_cluster, self.fsinfo_sector,
             self.backup_boot) = struct.unpack_from("<IHHIHH", bs, 36)
            self.label = bs[71:82].decode("ascii", "replace").rstrip()
            self.fs_type_text = bs[82:90].decode("ascii", "replace").rstrip()
            self.volume_id = struct.unpack_from("<I", bs, 67)[0]
        self.root_sectors = ceil_div(self.root_entries * 32, SECTOR)
        self.fat_start = self.reserved
        self.root_start = self.fat_start + self.num_fats * self.fat_sectors
        self.data_start = self.root_start + self.root_sectors
        self.cluster_bytes = self.spc * SECTOR
        self.clusters = (self.total_sectors - self.data_start) // self.spc
        if self.clusters <= MAX_FAT12:
            raise FatError("FAT12 not supported")
        self.fat_type = 16 if self.clusters <= MAX_FAT16 else 32
        if self.fat_type == 32 and fatsz16:
            raise FatError("cluster count says FAT32 but BPB is FAT16 style")
        if self.fat_type == 16 and not fatsz16:
            raise FatError("cluster count says FAT16 but BPB is FAT32 style")
        need = ceil_div((self.clusters + 2) * (2 if self.fat_type == 16 else 4), SECTOR)
        if self.fat_sectors < need:
            raise FatError("FAT too small for the cluster count")
        if size is not None and self.total_sectors * SECTOR > size:
            raise FatError("volume larger than its partition")
        self.boot_sector = bs
        self._fat = None

    def _read(self, off, n):
        self.f.seek(self.offset + off)
        data = self.f.read(n)
        if len(data) != n:
            raise FatError("short read at %d" % (self.offset + off))
        return data

    def fat_bytes(self, index=0):
        return self._read((self.fat_start + index * self.fat_sectors) * SECTOR,
                          self.fat_sectors * SECTOR)

    @property
    def fat(self):
        if self._fat is None:
            raw = self.fat_bytes(0)
            n = self.clusters + 2
            if self.fat_type == 16:
                a = array.array("H")
                a.frombytes(raw[: 2 * n])
            else:
                a = array.array("I")
                a.frombytes(raw[: 4 * n])
            if struct.pack("=H", 1) != b"\x01\x00":
                a.byteswap()
            if self.fat_type == 32:
                a = array.array("I", (x & 0x0FFFFFFF for x in a))
            self._fat = a
        return self._fat

    def is_eoc(self, v):
        return v >= (0xFFF8 if self.fat_type == 16 else 0x0FFFFFF8)

    def chain(self, first, limit=None):
        """Cluster list of a chain. Raises on loops, bad links or free clusters."""
        fat = self.fat
        out = []
        c = first
        maxn = limit or self.clusters
        while True:
            if not 2 <= c < self.clusters + 2:
                raise FatError("chain from %d hits bad cluster %d" % (first, c))
            out.append(c)
            if len(out) > maxn:
                raise FatError("chain from %d is longer than %d clusters (loop or wrong size)"
                               % (first, maxn))
            nxt = fat[c]
            if self.is_eoc(nxt):
                return out
            if nxt == 0:
                raise FatError("chain from %d runs into a free cluster" % first)
            c = nxt

    def free_count(self):
        fat = self.fat
        return sum(1 for i in range(2, self.clusters + 2) if fat[i] == 0)

    def fsinfo(self):
        """(free_count, next_free) from FSInfo (FAT32), or None."""
        if self.fat_type != 32 or not self.fsinfo_sector:
            return None
        s = self._read(self.fsinfo_sector * SECTOR, SECTOR)
        if struct.unpack_from("<I", s, 0)[0] != 0x41615252 or \
                struct.unpack_from("<I", s, 484)[0] != 0x61417272:
            raise FatError("bad FSInfo signature")
        return struct.unpack_from("<II", s, 488)

    def cluster_offset(self, c):
        return (self.data_start + (c - 2) * self.spc) * SECTOR

    def _dir_raw(self, first_cluster):
        if first_cluster == 0:
            if self.fat_type == 32:
                first_cluster = self.root_cluster
            else:
                return self._read(self.root_start * SECTOR, self.root_sectors * SECTOR)
        return b"".join(self._read(self.cluster_offset(c), self.cluster_bytes)
                        for c in self.chain(first_cluster))

    def listdir(self, first_cluster=0, include_dots=False):
        raw = self._dir_raw(first_cluster)
        out = []
        lfn_parts = {}
        lfn_sum = None
        for i in range(0, len(raw), 32):
            e = raw[i:i + 32]
            b0 = e[0]
            if b0 == 0:
                break
            if b0 == 0xE5:
                lfn_parts, lfn_sum = {}, None
                continue
            attr = e[11]
            if attr & 0x3F == ATTR_LFN:
                seq = b0 & 0x1F
                if b0 & 0x40:
                    lfn_parts, lfn_sum = {}, e[13]
                if e[13] != lfn_sum:
                    lfn_parts, lfn_sum = {}, None
                    continue
                lfn_parts[seq] = e[1:11] + e[14:26] + e[28:32]
                continue
            if attr & ATTR_VOLUME_ID:
                lfn_parts, lfn_sum = {}, None
                continue
            sfn = e[0:11]
            if sfn[0] == 0x05:
                sfn = b"\xe5" + sfn[1:]
            nt = e[12]
            base = sfn[0:8].decode("latin-1").rstrip()
            ext = sfn[8:11].decode("latin-1").rstrip()
            if nt & NT_LOWER_BASE:
                base = base.lower()
            if nt & NT_LOWER_EXT:
                ext = ext.lower()
            short = base + ("." + ext if ext else "")
            name = short
            has_lfn = False
            if lfn_parts and lfn_sum == lfn_checksum(e[0:11]) and \
                    sorted(lfn_parts) == list(range(1, len(lfn_parts) + 1)):
                units = b"".join(lfn_parts[k] for k in sorted(lfn_parts))
                text = units.decode("utf-16-le", "replace")
                name = text.split("\x00", 1)[0]
                has_lfn = True
            lfn_parts, lfn_sum = {}, None
            hi, lo, size = struct.unpack_from("<H", e, 20)[0], struct.unpack_from("<H", e, 26)[0], \
                struct.unpack_from("<I", e, 28)[0]
            fc = (hi << 16) | lo if self.fat_type == 32 else lo
            if not include_dots and short in (".", ".."):
                continue
            out.append(DirEntry(name, short, attr, fc, size, nt, has_lfn))
        return out

    def lookup(self, path):
        """DirEntry for a path (case-insensitive), or None. '/' returns a fake root entry."""
        parts = [p for p in path.strip("/").split("/") if p]
        cur = DirEntry("/", "/", ATTR_DIRECTORY, 0, 0, 0, False)
        for p in parts:
            if not cur.is_dir:
                return None
            pu = p.upper()
            for e in self.listdir(cur.first_cluster):
                if e.name.upper() == pu or e.short.upper() == pu:
                    cur = e
                    break
            else:
                return None
        return cur

    def walk(self, first_cluster=0, prefix=""):
        """Yields (path, DirEntry) for everything below a directory."""
        for e in self.listdir(first_cluster):
            p = prefix + "/" + e.name
            yield p, e
            if e.is_dir:
                yield from self.walk(e.first_cluster, p)

    def file_clusters(self, entry):
        if entry.first_cluster == 0:
            return []
        return self.chain(entry.first_cluster, ceil_div(max(entry.size, 1), self.cluster_bytes))

    def extent(self, entry):
        """(byte offset in volume, cluster count, contiguous?) of a file."""
        cl = self.file_clusters(entry)
        if not cl:
            return 0, 0, True
        contiguous = all(cl[i + 1] == cl[i] + 1 for i in range(len(cl) - 1))
        return self.cluster_offset(cl[0]), len(cl), contiguous

    def read_file(self, entry, length=None):
        n = entry.size if length is None else min(length, entry.size)
        out = bytearray()
        for c in self.file_clusters(entry):
            if len(out) >= n:
                break
            out += self._read(self.cluster_offset(c), self.cluster_bytes)
        return bytes(out[:n])

    def read_path(self, path):
        e = self.lookup(path)
        if e is None or e.is_dir:
            raise FatError("no file %s" % path)
        return self.read_file(e)
