"""Unit tests for fatfs.py (run: cd tools/sdcard && python3 -m unittest)."""

import io
import os
import struct
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fatfs  # noqa: E402
from fatfs import MIB, SECTOR, FatBuilder, FatError, FatGeometry, FatVolume  # noqa: E402


def render_to_bytes(builder):
    size = builder.geo.total_sectors * SECTOR
    buf = bytearray(size)
    writes, zeros = builder.render()
    for off, data in writes:
        buf[off:off + len(data)] = data
    for off, ln in zeros:
        assert off + ln <= size
    return buf


class SizeTests(unittest.TestCase):
    def test_parse(self):
        self.assertEqual(fatfs.parse_size("16KiB"), 16384)
        self.assertEqual(fatfs.parse_size("4M"), 4 * MIB)
        self.assertEqual(fatfs.parse_size("2GB"), 2 * 10 ** 9)
        self.assertEqual(fatfs.parse_size("2GiB"), 2 * 1024 ** 3)
        self.assertEqual(fatfs.parse_size("1977614336"), 1977614336)
        self.assertEqual(fatfs.parse_size("1.5MiB"), 3 * MIB // 2)
        for bad in ("", "x", "4QB", "0.3B"):
            with self.assertRaises(ValueError):
                fatfs.parse_size(bad)


class NameTests(unittest.TestCase):
    def test_plain(self):
        self.assertEqual(fatfs.plain_sfn("slot_00.txt"),
                         (b"SLOT_00 TXT", fatfs.NT_LOWER_BASE | fatfs.NT_LOWER_EXT))
        self.assertEqual(fatfs.plain_sfn("012345.jpg"), (b"012345  JPG", fatfs.NT_LOWER_EXT))
        self.assertEqual(fatfs.plain_sfn("README"), (b"README     ", 0))
        self.assertEqual(fatfs.plain_sfn("html"), (b"HTML       ", fatfs.NT_LOWER_BASE))
        for long in ("edit_config.html", "a.b.c", "Mixed.txt", "with space.txt",
                     "toolongname.txt", "a+b.txt", ".hidden"):
            self.assertIsNone(fatfs.plain_sfn(long), long)

    def test_alias_unique(self):
        taken = set()
        a = fatfs.make_sfn_for_lfn("edit_config_raw.html", taken)
        taken.add(a)
        b = fatfs.make_sfn_for_lfn("edit_config_template.html", taken)
        self.assertEqual(a, b"EDIT_C~1HTM")
        self.assertEqual(b, b"EDIT_C~2HTM")

    def test_lfn_checksum(self):
        # Known value: "FOO     BAR".
        s = 0
        for c in b"FOO     BAR":
            s = (((s & 1) << 7) + (s >> 1) + c) & 0xFF
        self.assertEqual(fatfs.lfn_checksum(b"FOO     BAR"), s)
        ents = fatfs.lfn_entries("a_very_long_file_name_indeed.html", b"A_VERY~1HTM")
        self.assertEqual(len(ents), 3)
        self.assertEqual(ents[0][0], 0x43)
        self.assertTrue(all(e[11] == fatfs.ATTR_LFN for e in ents))


class MbrTests(unittest.TestCase):
    def test_roundtrip(self):
        parts = [(0x0E, 8192, 131072), (0x0C, 139264, 524288), (0x0C, 663552, 1000000)]
        mbr = fatfs.build_mbr(parts, 0x12345678)
        disk_id, got = fatfs.parse_mbr(mbr)
        self.assertEqual(disk_id, 0x12345678)
        self.assertEqual([(p["type"], p["first_lba"], p["sector_count"]) for p in got], parts)
        with self.assertRaises(FatError):
            fatfs.parse_mbr(bytes(512))


class VolumeTests(unittest.TestCase):
    def build(self, fat_type, mib, cluster, files):
        geo = FatGeometry(fat_type, mib * MIB // SECTOR, cluster, 1 * MIB)
        b = FatBuilder(geo, "TEST", 0x1234, 0)
        for path, data in files:
            if isinstance(data, int):
                b.add_file(path, size=data)
            else:
                b.add_file(path, data=data)
        b.layout()
        img = render_to_bytes(b)
        return b, FatVolume(io.BytesIO(bytes(img)))

    def check_roundtrip(self, fat_type, mib, cluster):
        names = ["short.txt", "UPPER.TXT", "Mixed Case Name.html", "caf\u00e9.txt",
                 "a.b.c.d", "edit_config_raw.html", "edit_config_template.html",
                 "x" * 100 + ".txt"]
        files = [("dir/" + n, ("data of %s" % n).encode()) for n in names]
        files += [("big/zero.bin", 300000), ("big/second.bin", 5000), ("top.txt", b"top")]
        b, v = self.build(fat_type, mib, cluster, files)
        self.assertEqual(v.fat_type, fat_type)
        self.assertEqual(v.label, "TEST")
        listing = {p: e for p, e in v.walk()}
        for n in names:
            e = listing["/dir/" + n]
            self.assertEqual(v.read_file(e), ("data of %s" % n).encode())
            self.assertEqual(v.lookup("/DIR/" + n.upper()).first_cluster, e.first_cluster)
        z = listing["/big/zero.bin"]
        off, ncl, contiguous = v.extent(z)
        self.assertTrue(contiguous)
        self.assertEqual(ncl, fatfs.ceil_div(300000, cluster))
        self.assertEqual(v.read_file(z), bytes(300000))
        self.assertFalse(listing["/dir/short.txt"].has_lfn)
        self.assertTrue(listing["/dir/Mixed Case Name.html"].has_lfn)
        self.assertEqual(v.free_count(), b.free_clusters)
        if fat_type == 32:
            self.assertEqual(v.fsinfo()[0], b.free_clusters)

    def test_fat16(self):
        self.check_roundtrip(16, 32, 2048)

    def test_fat32(self):
        self.check_roundtrip(32, 48, 512)

    def test_alignment(self):
        geo = FatGeometry(32, 80 * MIB // SECTOR, 1024, 4 * MIB)
        self.assertEqual(geo.data_start * SECTOR % (4 * MIB), 0)
        b = FatBuilder(geo, "T", 1, 0)
        b.add_file("a/small.txt", data=b"x")
        f = b.add_file("a/big.bin", size=8192, align=4 * MIB)
        b.layout()
        self.assertEqual(geo.cluster_offset(f.first_cluster) % (4 * MIB), 0)

    def test_pad_owns_alignment_gaps(self):
        geo = FatGeometry(32, 80 * MIB // SECTOR, 1024, 4 * MIB)
        b = FatBuilder(geo, "T", 1, 0)
        b.pad_alignment(tail_align=4 * MIB)
        b.add_file("a/small.txt", data=b"x")
        f1 = b.add_file("a/big.bin", size=8192, align=4 * MIB)
        f2 = b.add_file("a/next.bin", size=4096, align=4 * MIB, zero=False)
        b.layout()
        per_au = 4 * MIB // 1024
        # Gaps: before big.bin, between big.bin and next.bin, and after next.bin (tail).
        want = [c for c in range(2, f2.first_cluster + per_au)
                if not (f1.first_cluster <= c < f1.first_cluster + 8 or
                        f2.first_cluster <= c < f2.first_cluster + 4)]
        used_by_tree = {d.first_cluster + i for d in [b.root] + b.dirs
                        for i in range(d.nclusters)}
        used_by_tree |= {f.first_cluster for f in b.files if f.data is not None}
        self.assertEqual(b.pad.clusters, [c for c in want if c not in used_by_tree])
        self.assertEqual(geo.cluster_offset(b.next_cluster) % (4 * MIB), 0)
        img = render_to_bytes(b)
        _, zeros = b.render()
        off2 = geo.cluster_offset(f2.first_cluster)
        self.assertFalse(any(o <= off2 < o + n for o, n in zeros))      # zero=False honoured
        v = FatVolume(io.BytesIO(bytes(img)))
        e = v.lookup("/ALIGNPAD.SYS")
        self.assertEqual(e.attr & 0x07, 0x07)
        self.assertEqual(v.file_clusters(e), b.pad.clusters)
        self.assertEqual(v.free_count(), b.free_clusters)
        self.assertEqual(v.fsinfo()[0], b.free_clusters)
        free = [c for c in range(2, v.clusters + 2) if v.fat[c] == 0]
        self.assertEqual(free[0], b.next_cluster)

    def test_bad_names_rejected(self):
        geo = FatGeometry(16, 32 * MIB // SECTOR, 2048, 1 * MIB)
        b = FatBuilder(geo, "T", 1, 0)
        for bad in ('a"b.txt', "a*b.txt", "a:b", "a<b", "a>b", "a?b", "a\\b", "a|b",
                    "tab\tname", "nl\nname", "del\x7f", "trailing.", "trailing ", ".", ".."):
            with self.assertRaises(FatError, msg=repr(bad)):
                b.add_file("dir/" + bad, data=b"x")
            with self.assertRaises(FatError, msg=repr(bad)):
                b.mkdir("ok/" + bad + "/sub")
        b.add_file("dir/fine name (1) & more.html", data=b"x")
        b.add_file("dir/caf\u00e9.txt", data=b"x")
        b.layout()

    def test_fat_type_limits(self):
        with self.assertRaises(FatError):
            FatGeometry(32, 256 * MIB // SECTOR, 4096, 4 * MIB)  # too few clusters for FAT32
        self.assertEqual(fatfs.choose_cluster_bytes(32, 256 * MIB // SECTOR, 4096), 2048)
        self.assertEqual(fatfs.choose_cluster_bytes(16, 64 * MIB // SECTOR, 4096), 4096)

    def test_full(self):
        geo = FatGeometry(16, 16 * MIB // SECTOR, 2048, 1 * MIB)
        b = FatBuilder(geo, "T", 1, 0)
        b.add_file("huge.bin", size=20 * MIB)
        with self.assertRaises(FatError):
            b.layout()

    def test_fragmentation_detected(self):
        b, v = self.build(32, 48, 512, [("a.bin", 4096), ("b.bin", 4096)])
        img = bytearray(v.f.getvalue())
        # Swap the second cluster of a.bin with the second cluster of b.bin in the FAT.
        a, bb = v.lookup("/a.bin").first_cluster, v.lookup("/b.bin").first_cluster
        fat_off = v.fat_start * SECTOR
        struct.pack_into("<I", img, fat_off + 4 * a, bb + 1)
        struct.pack_into("<I", img, fat_off + 4 * bb, a + 1)
        v2 = FatVolume(io.BytesIO(bytes(img)))
        self.assertFalse(v2.extent(v2.lookup("/a.bin"))[2])


if __name__ == "__main__":
    unittest.main()
