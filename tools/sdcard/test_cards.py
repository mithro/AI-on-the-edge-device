"""Card image tests for prepare_sdcard.py and read_card.py.

Run: cd tools/sdcard && python3 -m unittest
Builds sparse 2 GB and 8 GB images in a temp directory (a few MB of real disk each).

Independent cross-checks, used when available:
  * ESP-IDF's own FatFS (ff.c) compiled for the host (needs gcc and an ESP-IDF tree: set
    FATFS_SRC or IDF_PATH, or keep esp-idf next to the repo; /home/user/fw/esp-idf is also
    tried). The skip message says what was looked for. It mounts every partition both
    through the MBR and as a "super floppy" at the partition offset (what the firmware does),
    lists every file and checks with FatFS's fast-seek link map that it is one fragment.
  * pyfatfs (pip install pyfatfs).
  * file(1) for the MBR.
"""

import atexit
import datetime
import io
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import fatfs  # noqa: E402
import prepare_sdcard as prep  # noqa: E402
import read_card  # noqa: E402
from fatfs import MIB, SECTOR, FatGeometry, FatVolume  # noqa: E402

REPO = os.path.normpath(os.path.join(HERE, "..", ".."))
SD_CARD = os.path.join(REPO, "sd-card")


DEFAULT_FATFS_SRC = "/home/user/fw/esp-idf/components/fatfs/src"


def fatfs_src_candidates():
    cands = [os.environ.get("FATFS_SRC")]
    if os.environ.get("IDF_PATH"):
        cands.append(os.path.join(os.environ["IDF_PATH"], "components", "fatfs", "src"))
    cands += [os.path.join(REPO, "..", "esp-idf", "components", "fatfs", "src"),
              os.path.expanduser("~/esp/esp-idf/components/fatfs/src"),
              DEFAULT_FATFS_SRC]
    return [c for c in cands if c]


def fatfs_src(cands=None):
    for c in fatfs_src_candidates() if cands is None else cands:
        if c and os.path.isfile(os.path.join(c, "ff.c")):
            return c
    return None


def host_fatfs_skip_reason(cands=None, cc=None):
    """Why the host FatFS cross-check cannot run, or None if it can."""
    cands = fatfs_src_candidates() if cands is None else cands
    cc = (shutil.which("gcc") or shutil.which("cc")) if cc is None else cc
    if not fatfs_src(cands):
        return ("ESP-IDF FatFS source (ff.c) not found; set FATFS_SRC to an ESP-IDF "
                "components/fatfs/src folder (looked in: %s)" % ", ".join(cands))
    if not cc:
        return "no C compiler (gcc or cc) on PATH"
    return None


_HOST_BIN = None


def host_fatfs():
    """Path of the compiled host FatFS driver, or None."""
    global _HOST_BIN
    if _HOST_BIN is not None:
        return _HOST_BIN or None
    src = fatfs_src()
    cc = shutil.which("gcc") or shutil.which("cc")
    if not src or not cc:
        _HOST_BIN = ""
        print("note: host FatFS cross-checks skipped: %s" % host_fatfs_skip_reason(),
              file=sys.stderr)
        return None
    d = tempfile.mkdtemp(prefix="fatfs_host_")
    atexit.register(shutil.rmtree, d, True)
    for n in ("ff.c", "ff.h", "ffunicode.c", "diskio.h"):
        shutil.copy(os.path.join(src, n), d)
    for n in ("ffconf.h", "fatfs_host.c"):
        shutil.copy(os.path.join(HERE, "hosttest", n), d)
    out = os.path.join(d, "fatfs_host")
    r = subprocess.run([cc, "-O2", "-o", out, "fatfs_host.c", "ff.c", "ffunicode.c"], cwd=d,
                       capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError("host FatFS build failed:\n" + r.stderr)
    _HOST_BIN = out
    return out


def run_host(img, vol, *args, check=True):
    r = subprocess.run([host_fatfs(), img, vol] + list(args), capture_output=True)
    if check and r.returncode:
        raise AssertionError("fatfs_host %s %s %s failed: %s" % (img, vol, args, r.stdout[-500:]))
    return r.stdout


def host_ls(img, vol):
    files, dirs = {}, set()
    for line in run_host(img, vol, "ls").decode("latin-1").splitlines():
        parts = line.split(" ")
        path = parts[1].split(":", 1)[1]
        if parts[0] == "D":
            dirs.add(path)
        elif parts[0] == "F":
            files[path] = (int(parts[2]), int(parts[3]), int(parts[4]))
        else:
            raise AssertionError("host FatFS: " + line)
    return files, dirs


def build(tmp, name, size, **kw):
    path = os.path.join(tmp, name)
    plan = prep.plan_card(fatfs.parse_size(size) if isinstance(size, str) else size,
                          SD_CARD, **kw)
    t = prep.ImageTarget(path, plan.card_bytes)
    try:
        prep.write_card(plan, t)
    finally:
        t.close()
    return path, plan


# ---------------------------------------------------------------------------------------------
# Simulated firmware writes (written from the design, not from read_card.py)

def slot_extent(img, part_index, path):
    """(absolute byte offset, length) of a slot file, asserting it is contiguous."""
    with open(img, "rb") as f:
        _, parts = fatfs.parse_mbr(f.read(SECTOR))
        p = parts[part_index - 1]
        v = FatVolume(f, p["first_lba"] * SECTOR)
        e = v.lookup(path)
        off, n, contiguous = v.extent(e)
        assert contiguous, path
        return p["first_lba"] * SECTOR + off, e.size


def fw_append_text(img, part_index, path, text):
    """Append like PreallocTextLog after a reboot: binary-search the first all-zero sector,
    find the last newline before it and write from there."""
    off, size = slot_extent(img, part_index, path)
    zero = bytes(SECTOR)
    with open(img, "r+b") as f:
        def sector(i):
            f.seek(off + i * SECTOR)
            return f.read(SECTOR)
        lo, hi = 0, size // SECTOR      # first all-zero sector is in [lo, hi]
        while lo < hi:
            mid = (lo + hi) // 2
            if sector(mid) == zero:
                hi = mid
            else:
                lo = mid + 1
        pos = 0
        if lo > 0:
            prev = sector(lo - 1)
            nl = prev.rfind(b"\n")
            pos = (lo - 1) * SECTOR + nl + 1 if nl >= 0 else (lo - 1) * SECTOR
        data = text.encode()
        assert pos + len(data) <= size
        # Overwrite any unfinished line from a "crash" with the new text, rest stays zero.
        f.seek(off + pos)
        f.write(data)
        tail_end = min(size, (lo + 1) * SECTOR)
        if off + pos + len(data) < off + tail_end:
            f.write(bytes(tail_end - pos - len(data)))


def fw_write_image(img, path, jpeg):
    off, size = slot_extent(img, 3, path)
    assert len(jpeg) <= size
    with open(img, "r+b") as f:
        f.seek(off)
        f.write(jpeg)
        pad = (-len(jpeg)) % SECTOR
        f.write(b"\0" * pad)        # only the final sector is padded


def fake_jpeg(rng, n):
    return b"\xff\xd8" + bytes(rng.getrandbits(8) for _ in range(n - 4)) + b"\xff\xd9"


# ---------------------------------------------------------------------------------------------

class CardTestBase(unittest.TestCase):
    size = None
    kw = {}

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="aiote_card_")
        cls.img, cls.plan = build(cls.tmp, "card.img", cls.size, **cls.kw)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def check_layout(self):
        st = os.stat(self.img)
        self.assertEqual(st.st_size, self.plan.card_bytes)
        self.assertLess(st.st_blocks * 512, 64 * MIB, "image should be sparse")
        with open(self.img, "rb") as f:
            _, parts = fatfs.parse_mbr(f.read(SECTOR))
        self.assertEqual([p["type"] for p in parts], [0x0E, 0x0C, 0x0C])
        self.assertEqual(parts[0]["first_lba"] * SECTOR, 4 * MIB)
        self.assertEqual(parts[0]["sector_count"] * SECTOR, 64 * MIB)
        self.assertEqual(parts[1]["sector_count"] * SECTOR, 256 * MIB)
        end = 0
        for p in parts:
            self.assertEqual(p["first_lba"] * SECTOR % (4 * MIB), 0)
            self.assertEqual(p["sector_count"] * SECTOR % (4 * MIB), 0)
            self.assertGreaterEqual(p["first_lba"], end)
            end = p["first_lba"] + p["sector_count"]
        self.assertLessEqual(end * SECTOR, self.plan.card_bytes)
        self.assertGreater(end * SECTOR, self.plan.card_bytes - 4 * MIB)

    def check_manifests(self):
        card = read_card.Card(self.img)
        try:
            p2 = card.vols[2].read_path("/log/manifest.txt").decode()
            p3 = card.vols[3].read_path("/manifest.txt").decode()
        finally:
            card.close()
        self.assertEqual(p2, "kind=message dir=log/message slots=32 bytes=4194304 ext=txt\n"
                             "kind=data dir=log/data slots=32 bytes=1048576 ext=txt\n"
                             "kind=images dir=log/images slots=32 bytes=1048576 ext=txt\n")
        lines = p3.splitlines()
        roi, raw = self.plan.image_kinds
        self.assertEqual(lines, ["kind=roi dir=roi slots=%d bytes=16384 ext=jpg" % roi.slots,
                                 "kind=raw dir=raw slots=%d bytes=262144 ext=jpg" % raw.slots])
        return roi.slots, raw.slots

    def check_volumes(self, labels=("AIOTE_RO", "AIOTE_LOG", "AIOTE_IMG"), types=(16, 32, 32)):
        card = read_card.Card(self.img)
        try:
            for i, (label, t) in enumerate(zip(labels, types), 1):
                v = card.vols[i]
                self.assertEqual((v.label, v.fat_type), (label, t))
                self.assertEqual(v.data_start * SECTOR % (4 * MIB), 0)
                self.assertEqual(v.hidden_sectors, card.parts[i - 1]["first_lba"])
            self.assertEqual(card.vols[3].cluster_bytes, 16384)
            # Text slots and the first slot of each image kind start on 4 MiB boundaries.
            for idx, kinds in card.kinds.items():
                v = card.vols[idx]
                for k in kinds:
                    ents = card.slot_entries(idx, k)
                    off, _, _ = v.extent(ents[0])
                    self.assertEqual(off % (4 * MIB), 0, k.name)
                    if idx == 2:
                        for e in ents.values():
                            self.assertEqual(v.extent(e)[0] % 4096, 0)
            # Partition 1 holds the web pages, the models and the config seed.
            names = {p for p, e in card.vols[1].walk() if not e.is_dir}
            self.assertIn("/html/index.html", names)
            self.assertIn("/config_seed/config.ini", names)
            self.assertTrue(any(n.startswith("/models/") and n.endswith(".tflite")
                                for n in names))
            self.assertFalse(any(n.startswith("/config_seed/") and n.endswith(".tflite")
                                 for n in names))
            with open(os.path.join(SD_CARD, "html", "index.html"), "rb") as f:
                self.assertEqual(card.vols[1].read_path("/html/index.html"), f.read())
        finally:
            card.close()

    def check_host_fatfs(self, expect_roi, expect_raw):
        if not host_fatfs():
            self.skipTest(host_fatfs_skip_reason() or "host FatFS build not available")
        for i, (fs_type, free) in enumerate(((2, None), (3, None), (3, None)), 1):
            b = self.plan.parts[i - 1].builder
            for mode in ("p", "f"):
                info = run_host(self.img, "%s%d" % (mode, i), "info").decode()
                self.assertIn("fs_type=%d " % fs_type, info)
                self.assertIn("label=%s " % self.plan.parts[i - 1].label, info)
                self.assertIn("free=%d\n" % b.free_clusters, info)
        files2, _ = host_ls(self.img, "f2")
        slots2 = [p for p in files2 if p.startswith("/log/") and p.endswith(".txt")
                  and "slot_" in p]
        self.assertEqual(len(slots2), 96)
        for p in slots2:
            size, sclust, frags = files2[p]
            self.assertEqual(frags, 1, p)
        files3, dirs3 = host_ls(self.img, "f3")
        roi = [p for p in files3 if p.startswith("/roi/")]
        raw = [p for p in files3 if p.startswith("/raw/")]
        self.assertEqual((len(roi), len(raw)), (expect_roi, expect_raw))
        self.assertIn("/tmp", dirs3)
        bad = [p for p in roi + raw if files3[p][2] != 1]
        self.assertEqual(bad, [])
        self.assertTrue(all(files3[p][0] == 16384 for p in roi))
        self.assertTrue(all(files3[p][0] == 262144 for p in raw))
        # FatFS and the Python reader agree on where a slot starts.
        card = read_card.Card(self.img)
        try:
            for path in ("/roi/000/000000.jpg", "/raw/%03d/%06d.jpg"
                         % ((expect_raw - 1) // 1000, expect_raw - 1)):
                self.assertEqual(card.vols[3].lookup(path).first_cluster, files3[path][1])
        finally:
            card.close()


class Card2GB(CardTestBase):
    size = "2GB"

    def test_layout_and_verify(self):
        self.check_layout()
        roi, raw = self.check_manifests()
        self.assertGreater(roi, 70000)
        self.assertGreater(raw, 1400)
        self.check_volumes()
        self.assertEqual(read_card.verify_path(self.img, deep=True, quiet=True), [])

    def test_split_is_75_25(self):
        roi, raw = self.plan.image_kinds
        share = roi.slots * roi.slot_bytes / (roi.slots * roi.slot_bytes +
                                              raw.slots * raw.slot_bytes)
        self.assertAlmostEqual(share, 0.75, delta=0.01)
        free = self.plan.parts[2].builder.free_clusters * 16384
        self.assertGreaterEqual(free, 32 * MIB)
        self.assertLess(free, 64 * MIB)

    def test_host_fatfs(self):
        roi, raw = self.plan.image_kinds
        self.check_host_fatfs(roi.slots, raw.slots)

    def test_file_command(self):
        if not shutil.which("file"):
            self.skipTest("no file(1)")
        out = subprocess.run(["file", self.img], capture_output=True, text=True).stdout
        self.assertIn("partition 1 : ID=0xe", out)
        self.assertIn("partition 3 : ID=0xc", out)
        self.assertIn("startsector 8192, 131072 sectors", out)

    def test_pyfatfs(self):
        try:
            from pyfatfs.PyFat import PyFat
        except ImportError:
            self.skipTest("pyfatfs not installed")

        class Slice(io.RawIOBase):
            def __init__(s, f, off, size):
                s.f, s.off, s.size, s.pos = f, off, size, 0

            def readable(s):
                return True

            def seekable(s):
                return True

            def writable(s):
                return False

            def seek(s, p, w=0):
                s.pos = p if w == 0 else (s.pos + p if w == 1 else s.size + p)
                return s.pos

            def tell(s):
                return s.pos

            def readinto(s, b):
                n = min(len(b), s.size - s.pos)
                if n <= 0:
                    return 0
                s.f.seek(s.off + s.pos)
                d = s.f.read(n)
                b[:len(d)] = d
                s.pos += len(d)
                return len(d)

        import warnings
        with open(self.img, "rb") as f, warnings.catch_warnings():
            warnings.simplefilter("ignore")
            _, parts = fatfs.parse_mbr(f.read(SECTOR))
            counts = []
            for p in parts:
                pf = PyFat()
                pf.set_fp(Slice(f, p["first_lba"] * SECTOR, p["sector_count"] * SECTOR))
                self.assertEqual(pf.fat_type, (16, 32, 32)[p["index"] - 1])
                n = 0
                for _, _, files in pf.root_dir.walk():
                    n += len(files)
                counts.append(n)
                if p["index"] == 2:
                    # pyfatfs ignores the NT lower-case flags, so it sees upper-case names.
                    e = pf.root_dir.get_entry("LOG/MANIFEST.TXT")
                    self.assertEqual(e.filesize, 172)
                    for kind in ("MESSAGE", "DATA", "IMAGES"):
                        for slot in range(32):
                            ent = pf.root_dir.get_entry("LOG/%s/SLOT_%02d.TXT" % (kind, slot))
                            chain = list(pf.get_cluster_chain(ent.get_cluster()))
                            self.assertEqual(len(chain) * pf.bytes_per_cluster, ent.filesize)
                            self.assertEqual(chain, list(range(chain[0],
                                                               chain[0] + len(chain))))
        roi, raw = self.plan.image_kinds
        self.assertEqual(counts[1], 98)                        # + manifest + ALIGNPAD.SYS
        self.assertEqual(counts[2], roi.slots + raw.slots + 2)

    def test_cli_info_and_verify(self):
        r = subprocess.run([sys.executable, os.path.join(HERE, "read_card.py"), "verify",
                            self.img], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("OK", r.stdout)
        r = subprocess.run([sys.executable, os.path.join(HERE, "read_card.py"), "info",
                            self.img], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("kind=roi", r.stdout)


class Card8GB(CardTestBase):
    size = "8GB"

    def test_layout_and_verify(self):
        self.check_layout()
        roi, raw = self.check_manifests()
        self.assertGreater(roi, 340000)
        self.assertGreater(raw, 7000)
        self.check_volumes()
        self.assertEqual(read_card.verify_path(self.img, quiet=True), [])
        card = read_card.Card(self.img)
        try:
            v = card.vols[3]
            top = v.lookup("/roi")
            dirs = v.listdir(top.first_cluster)
            self.assertEqual(len(dirs), (roi + 999) // 1000)
            self.assertEqual(len(v.listdir(dirs[0].first_cluster)), 1000)
            self.assertTrue(all(not e.has_lfn for e in v.listdir(dirs[0].first_cluster)))
        finally:
            card.close()

    def test_host_fatfs(self):
        roi, raw = self.plan.image_kinds
        self.check_host_fatfs(roi.slots, raw.slots)


class SimulatedFirmware(unittest.TestCase):
    """Writes like the firmware would, then extracts with read_card.py."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="aiote_fw_")
        cls.img, cls.plan = build(
            cls.tmp, "small.img", 512 * MIB, log_mib=64,
            text_specs=["message=4x1MiB", "data=4x64KiB", "images=4x64KiB"],
            image_specs=["roi=16KiBx5", "raw=256KiB@100"], img_free_mib=8)
        cls.blank = os.path.join(cls.tmp, "blank.img")
        subprocess.run(["cp", "--sparse=always", cls.img, cls.blank], check=True)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def fresh(self, name):
        path = os.path.join(self.tmp, name)
        subprocess.run(["cp", "--sparse=always", self.blank, path], check=True)
        return path

    def break_chain(self, img, part_index, path, at):
        """Mark cluster number `at` of a file's chain as free in every FAT copy."""
        card = read_card.Card(img)
        try:
            v = card.vols[part_index]
            cl = v.file_clusters(v.lookup(path))
            base = card.parts[part_index - 1]["first_lba"] * SECTOR + v.fat_start * SECTOR
            width = 2 if v.fat_type == 16 else 4
            fat_sectors, nfats = v.fat_sectors, v.num_fats
        finally:
            card.close()
        with open(img, "r+b") as f:
            for i in range(nfats):
                f.seek(base + i * fat_sectors * SECTOR + width * cl[at])
                f.write(bytes(width))

    def test_extract_survives_damaged_chains(self):
        rng = random.Random(7)
        img = self.fresh("chains.img")
        hdr = "# aiote slot day=%s kind=%s\n"
        t0 = 1797840000                                    # 2026-12-21 08:00 UTC
        msg = hdr % ("2026-12-21", "message") + "".join(
            "2026-12-21T08:%02d:00 INF line %d %s\n" % (i % 60, i, "y" * 60) for i in range(400))
        fw_append_text(img, 2, "/log/message/slot_01.txt", msg)
        fw_append_text(img, 2, "/log/message/slot_02.txt",
                       hdr % ("2026-12-22", "message") + "next\n")
        raw0 = fake_jpeg(rng, 200000)
        roi0 = fake_jpeg(rng, 4000)
        fw_write_image(img, "/raw/000/000000.jpg", raw0)
        fw_write_image(img, "/roi/000/000000.jpg", roi0)
        fw_append_text(img, 2, "/log/images/slot_01.txt", hdr % ("2026-12-21", "images") +
                       "%d,raw,0,%d,r.jpg\n%d,roi,0,%d,a.jpg\n" % (t0, len(raw0), t0, len(roi0)))
        self.break_chain(img, 2, "/log/message/slot_01.txt", 1)
        self.break_chain(img, 3, "/raw/000/000000.jpg", 2)
        out = os.path.join(self.tmp, "out_chains")
        card = read_card.Card(img)
        try:
            summary = read_card.extract(card, out)
        finally:
            card.close()
        with open(os.path.join(out, "logs", "message", "2026-12-21.txt")) as f:
            self.assertEqual(f.read(), msg)
        with open(os.path.join(out, "logs", "message", "2026-12-22.txt")) as f:
            self.assertIn("next", f.read())
        imgs = os.path.join(out, "images")
        with open(os.path.join(imgs, "raw", "20261221T080000Z_r.jpg"), "rb") as f:
            self.assertEqual(f.read(), raw0)
        with open(os.path.join(imgs, "roi", "20261221T080000Z_a.jpg"), "rb") as f:
            self.assertEqual(f.read(), roi0)
        self.assertIn("problems:", summary)
        self.assertIn("/log/message/slot_01.txt: chain from", summary)
        self.assertIn("raw slot 0: chain from", summary)
        self.assertIn("read raw from its first cluster", summary)
        self.assertIn("2 extracted", summary)

    def test_index_order_by_day_then_position(self):
        rng = random.Random(9)
        img = self.fresh("order.img")
        hdr = "# aiote slot day=%s kind=%s\n"
        t = 1797840000                                     # 2026-12-21 08:00 UTC
        a, b, c, d = (fake_jpeg(rng, n) for n in (3000, 3100, 3200, 3300))
        # Slot 03 holds an older day (2026-12-20) than slot 01 (2026-12-21): slot numbers wrap.
        # Its line for roi slot 2 has the largest unix time but is the oldest line.
        fw_write_image(img, "/roi/000/000002.jpg", a)
        fw_append_text(img, 2, "/log/images/slot_03.txt", hdr % ("2026-12-20", "images") +
                       "%d,roi,2,%d,old.jpg\n" % (t + 10 ** 6, len(a)))
        fw_write_image(img, "/roi/000/000002.jpg", b)
        fw_write_image(img, "/roi/000/000003.jpg", c)
        fw_write_image(img, "/roi/000/000003.jpg", d)
        # The clock jumped back during 2026-12-21: later lines carry smaller times.
        fw_append_text(img, 2, "/log/images/slot_01.txt", hdr % ("2026-12-21", "images") +
                       "%d,roi,3,%d,c.jpg\n" % (t + 600, len(c)) +
                       "%d,roi,2,%d,new.jpg\n" % (t - 86400 * 400, len(b)) +
                       "%d,roi,3,%d,d.jpg\n" % (t - 86400 * 400, len(d)))
        out = os.path.join(self.tmp, "out_order")
        card = read_card.Card(img)
        try:
            summary = read_card.extract(card, out)
        finally:
            card.close()
        got = {}
        for n in os.listdir(os.path.join(out, "images", "roi")):
            with open(os.path.join(out, "images", "roi", n), "rb") as f:
                got[n.split("_", 1)[1]] = f.read()
        self.assertEqual(got, {"new.jpg": b, "d.jpg": d}, summary)
        self.assertIn("4 index lines, 2 extracted, 2 older lines", summary)

    def test_write_and_extract(self):
        rng = random.Random(1)
        img = self.img
        self.assertEqual(read_card.verify_path(img, quiet=True), [])
        hdr = "# aiote slot day=%s kind=%s\n"
        # Day 1 message log: header and lines, then a "crash" leaves half a line, then after a
        # "reboot" the next append starts at the last newline and overwrites it.
        m = "/log/message/slot_01.txt"
        fw_append_text(img, 2, m, hdr % ("2026-12-21", "message") +
                       "".join("2026-12-21T08:%02d:00 INF line %d\n" % (i, i) for i in range(50)))
        fw_append_text(img, 2, m, "2026-12-21T09:00:00 INF half a li")
        fw_append_text(img, 2, m, "2026-12-21T09:01:00 INF after reboot\n")
        # A big append that crosses many sectors, then another append.
        big = "".join("2026-12-21T10:%02d:%02d DBG %s\n" % (i // 60, i % 60, "x" * 70)
                      for i in range(3000))
        fw_append_text(img, 2, m, big)
        fw_append_text(img, 2, m, "2026-12-21T23:59:59 INF last\n")
        fw_append_text(img, 2, "/log/message/slot_02.txt", hdr % ("2026-12-22", "message") +
                       "2026-12-22T00:00:01 INF next day\n")
        # Data log.
        fw_append_text(img, 2, "/log/data/slot_01.txt", hdr % ("2026-12-21", "data") +
                       "2026-12-21T08:30:00,main,123.456\n")
        # Images: slot 0 first holds an older, longer image (old garbage), then a new one.
        t0 = int(datetime.datetime(2026, 12, 21, 8, 0, tzinfo=datetime.timezone.utc)
                 .timestamp())
        old = fake_jpeg(rng, 16000)
        new = fake_jpeg(rng, 3001)
        raw0 = fake_jpeg(rng, 200000)
        fw_write_image(img, "/roi/000/000000.jpg", old)
        fw_write_image(img, "/roi/000/000000.jpg", new)
        roi1 = fake_jpeg(rng, 5000)
        fw_write_image(img, "/roi/000/000001.jpg", roi1)
        fw_write_image(img, "/raw/000/000000.jpg", raw0)
        index = (hdr % ("2026-12-21", "images") +
                 "%d,roi,0,%d,20261221-080000_dig1.jpg\n" % (t0, len(old)) +
                 "%d,roi,1,%d,20261221-080000_dig2.jpg\n" % (t0, len(roi1)) +
                 "%d,raw,0,%d,20261221-080000_raw.jpg\n" % (t0, len(raw0)) +
                 "%d,roi,0,%d,20261221-083000_dig1.jpg\n" % (t0 + 1800, len(new)) +
                 "%d,roi,9,100,20261221-083000_bad.jpg\n" % (t0 + 1800))
        fw_append_text(img, 2, "/log/images/slot_01.txt", index)

        self.assertEqual(read_card.verify_path(img, deep=True, quiet=True), [])
        out = os.path.join(self.tmp, "out")
        r = subprocess.run([sys.executable, os.path.join(HERE, "read_card.py"), "extract",
                            img, out], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        with open(os.path.join(out, "logs", "message", "2026-12-21.txt")) as f:
            text = f.read()
        self.assertTrue(text.startswith(hdr % ("2026-12-21", "message")))
        self.assertNotIn("half a li", text)
        self.assertIn("INF after reboot\n2026-12-21T10:00:00 DBG", text)
        self.assertTrue(text.endswith("INF last\n"))
        self.assertEqual(text.count("\n"), 1 + 50 + 1 + 3000 + 1)
        with open(os.path.join(out, "logs", "message", "2026-12-22.txt")) as f:
            self.assertIn("next day", f.read())
        with open(os.path.join(out, "logs", "data", "2026-12-21.txt")) as f:
            self.assertIn("123.456", f.read())
        imgs = os.path.join(out, "images")
        got = {os.path.join(k, n) for k in os.listdir(imgs)
               for n in os.listdir(os.path.join(imgs, k))}
        self.assertEqual(got, {"roi/20261221T083000Z_20261221-083000_dig1.jpg",
                               "roi/20261221T080000Z_20261221-080000_dig2.jpg",
                               "raw/20261221T080000Z_20261221-080000_raw.jpg"})
        with open(os.path.join(imgs, "roi", "20261221T083000Z_20261221-083000_dig1.jpg"),
                  "rb") as f:
            self.assertEqual(f.read(), new)
        with open(os.path.join(imgs, "raw", "20261221T080000Z_20261221-080000_raw.jpg"),
                  "rb") as f:
            self.assertEqual(f.read(), raw0)
        with open(os.path.join(out, "summary.txt")) as f:
            summary = f.read()
        self.assertIn("5 index lines, 3 extracted, 1 older lines for reused slots", summary)
        self.assertIn("index names roi slot 9, not on the card", summary)
        if host_fatfs():
            # The firmware's FatFS sees the same text through the file system.
            self.assertTrue(run_host(img, "f2", "cat", m).decode().startswith(
                hdr % ("2026-12-21", "message")))
            # Normal FatFS writes in tmp/ (alignment work files) do not disturb the slots.
            self.assertIn(b"OK 1000000", run_host(img, "f3", "mkfile", "/tmp/work.jpg",
                                                  "1000000"))
            self.assertEqual(read_card.verify_path(img, quiet=True), [])
            # FatFS put the work file after the last slot, in an allocation unit of its own
            # (the alignment gaps belong to ALIGNPAD.SYS).
            card = read_card.Card(img)
            try:
                v = card.vols[3]
                work = v.file_clusters(v.lookup("/tmp/work.jpg"))
                last = max(c for k in card.kinds[3] for e in card.slot_entries(3, k).values()
                           for c in v.file_clusters(e))
                self.assertGreater(work[0], last)
                self.assertEqual(v.cluster_offset(work[0]) % (4 * MIB), 0)
            finally:
                card.close()

    def test_verify_catches_damage(self):
        img2 = os.path.join(self.tmp, "damaged.img")
        subprocess.run(["cp", "--sparse=always", self.img, img2], check=True)
        card = read_card.Card(img2)
        try:
            v = card.vols[3]
            p3 = card.parts[2]["first_lba"] * SECTOR
            cl = v.file_clusters(v.lookup("/raw/000/000000.jpg"))
            fat_off = p3 + v.fat_start * SECTOR
            roi_dir = v.lookup("/roi/000")
            raw_dir = v._dir_raw(roi_dir.first_cluster)
        finally:
            card.close()
        with open(img2, "r+b") as f:
            # Fragment raw slot 0: its chain jumps over one cluster (in both FATs).
            for i in range(2):
                base = fat_off + i * v.fat_sectors * SECTOR
                f.seek(base + 4 * cl[3])
                f.write(struct.pack("<I", cl[5]))
            # Change the size of roi slot 2 in its directory entry.
            pos = raw_dir.find(b"000002  JPG")
            f.seek(p3 + v.cluster_offset(roi_dir.first_cluster) + pos + 28)
            f.write(struct.pack("<I", 1234))
        probs = read_card.verify_path(img2, quiet=True)
        self.assertTrue(any("/raw/000/000000.jpg" in p for p in probs), probs)
        self.assertTrue(any("/roi/000/000002.jpg: size 1234" in p for p in probs), probs)


class DeviceAndCli(unittest.TestCase):
    """The --device path on a regular file full of old data, and CLI guard rails."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="aiote_dev_")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def cli(self, *args):
        return subprocess.run([sys.executable, os.path.join(HERE, "prepare_sdcard.py")] +
                              list(args), capture_output=True, text=True,
                              stdin=subprocess.DEVNULL)

    def fake_card(self, size, fill=b"\xa5"):
        dev = os.path.join(self.tmp, "fake_card")
        chunk = fill * MIB
        with open(dev, "wb") as f:
            for _ in range(size // MIB):
                f.write(chunk)
        return dev

    def slot_bytes(self, dev):
        """{(partition, kind): set of byte values seen in its slot files}."""
        out = {}
        card = read_card.Card(dev)
        try:
            for idx in (2, 3):
                v = card.vols[idx]
                for k in card.kinds[idx]:
                    seen = set()
                    for e in card.slot_entries(idx, k).values():
                        seen |= set(v.read_file(e))
                    out[(idx, k.name)] = seen
            card.f.seek(SECTOR)
            gpt_zone = card.f.read(4 * MIB - SECTOR)
        finally:
            card.close()
        return out, gpt_zone

    def test_device_path(self):
        size = 420 * MIB
        dev = self.fake_card(size)
        args = ["--device", dev, "--log-mib", "64", "--text", "message=8x4MiB",
                "--text", "data=8x1MiB", "--text", "images=8x1MiB", "--img-free-mib", "8"]
        r = self.cli(*(args + ["-q"]))
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("--yes-really-erase", r.stderr)
        # Not on a terminal: --expect-size is required and must match.
        r = self.cli(*(args + ["--yes-really-erase", "-q"]))
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("--expect-size", r.stderr)
        self.assertIn("About to ERASE", r.stderr)
        r = self.cli(*(args + ["--yes-really-erase", "--expect-size", str(size + 512), "-q"]))
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("does not match", r.stderr)
        with open(dev, "rb") as f:
            self.assertEqual(f.read(MIB), b"\xa5" * MIB)      # nothing written so far
        r = self.cli(*(args + ["--yes-really-erase", "--expect-size", str(size)]))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("flushing", r.stderr)
        self.assertIn("written to the card 100%", r.stderr)
        self.assertIn("old data left in place", r.stdout)
        self.assertEqual(read_card.verify_path(dev, deep=True, quiet=True), [])
        seen, gpt_zone = self.slot_bytes(dev)
        for (idx, kind), vals in seen.items():
            # Text slots are zeroed; image slots keep the old data by default on a device.
            self.assertEqual(vals, {0} if idx == 2 else {0xA5}, kind)
        self.assertEqual(gpt_zone.count(0), len(gpt_zone))
        card = read_card.Card(dev)
        try:
            self.assertEqual(card.vols[3].cluster_bytes, 4096)  # small P3 falls back
        finally:
            card.close()
        # The second run sees the first run's partitions.
        r = self.cli(*(args + ["--yes-really-erase", "--expect-size", str(size), "-q",
                               "--zero-images"]))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("label 'AIOTE_LOG'", r.stderr)
        seen, _ = self.slot_bytes(dev)
        self.assertTrue(all(vals == {0} for vals in seen.values()), seen)
        self.assertEqual(read_card.verify_path(dev, deep=True, quiet=True), [])

    def test_error_messages(self):
        r = self.cli("--size", "2GB", "--plan-only", "--img-free-mib", "5000", "-q")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("--img-free-mib 5000 is more than partition 3", r.stderr)
        self.assertNotIn("fixed image slot counts", r.stderr)
        r = self.cli("--size", "2GB", "--plan-only", "--log-mib", "4096", "-q")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("too small for --ro-mib 64 and --log-mib 4096", r.stderr)
        self.assertIn("the largest --log-mib that fits with --ro-mib 64 is", r.stderr)
        r = self.cli("--size", "2GB", "--plan-only", "--log-mib", "6", "-q")
        self.assertIn("--log-mib must be a positive multiple of 4", r.stderr)
        r = self.cli("--size", "2GB", "--plan-only", "--text", "message=64x4MiB", "-q")
        self.assertIn("the text slots need 256 MiB", r.stderr)
        self.assertIn("use --log-mib 2", r.stderr)
        r = self.cli("--size", "1GB", "--plan-only", "--image", "roi=16KiBx100000", "-q")
        self.assertIn("the fixed image slot counts (roi x100000) need", r.stderr)
        r = self.cli("--size", "2GB", "--plan-only", "--img-free-mib", "-1", "-q")
        self.assertIn("must not be negative", r.stderr)

    def test_guard_rails(self):
        img = os.path.join(self.tmp, "a.img")
        r = self.cli("--size", "2GB", img, "-q")
        self.assertEqual(r.returncode, 0, r.stderr)
        r = self.cli("--size", "2GB", img, "-q")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("--force", r.stderr)
        r = self.cli("--size", "200MiB", os.path.join(self.tmp, "b.img"))
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("too small", r.stderr)
        r = self.cli("--size", "4GB", "--plan-only", "--roi-percent", "50")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("roi", r.stdout)
        self.assertFalse(os.path.exists(os.path.join(self.tmp, "b.img")))

    def test_config_dir(self):
        cfg = os.path.join(self.tmp, "config")
        os.makedirs(os.path.join(cfg, "certs"))
        with open(os.path.join(cfg, "config.ini"), "w") as f:
            f.write("[Digits]\nModel = /config/my-model.tflite\n")
        with open(os.path.join(cfg, "my-model.tflite"), "wb") as f:
            f.write(b"TFL3" * 100)
        with open(os.path.join(cfg, "certs", "ca.crt"), "w") as f:
            f.write("cert")
        img = os.path.join(self.tmp, "c.img")
        r = self.cli("--size", "1GB", "--config-dir", cfg, "--no-demo", img, "-q")
        self.assertEqual(r.returncode, 0, r.stderr)
        card = read_card.Card(img)
        try:
            v = card.vols[1]
            self.assertEqual(v.read_path("/config_seed/config.ini"),
                             b"[Digits]\nModel = /config/my-model.tflite\n")
            self.assertEqual(v.read_path("/config_seed/certs/ca.crt"), b"cert")
            self.assertEqual(v.read_path("/models/my-model.tflite"), b"TFL3" * 100)
            self.assertIsNone(v.lookup("/config_seed/my-model.tflite"))
            self.assertIsNone(v.lookup("/demo"))
            self.assertIsNone(v.lookup("/config_seed/ref0.jpg"))  # only the given folder
        finally:
            card.close()


class Helpers(unittest.TestCase):
    """Unit tests of the pieces behind --device, --from-old-card and the readers."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="aiote_unit_")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def small_plan(self, **kw):
        return prep.plan_card(512 * MIB, SD_CARD, log_mib=64,
                              text_specs=["message=4x1MiB", "data=4x64KiB", "images=4x64KiB"],
                              image_specs=["roi=16KiBx5", "raw=256KiB@100"], img_free_mib=8,
                              **kw)

    # -- write order ----------------------------------------------------------------------
    def test_write_order(self):
        plan = self.small_plan()
        log = []

        class Rec:
            def begin(s, total):
                log.append(("begin", total))

            def write(s, off, data):
                log.append(("write", off, bytes(data)))

            def zero(s, off, ln):
                log.append(("zero", off, ln))

            def sync(s, label=None):
                log.append(("sync",))

        prep.write_card(plan, Rec())
        self.assertEqual(log[0][0], "begin")
        self.assertEqual(log[1], ("write", 0, bytes(SECTOR)))   # old MBR gone first
        self.assertEqual(log[2], ("sync",))
        self.assertEqual(log[-1], ("write", 0, plan.mbr()))     # new MBR last
        self.assertEqual(log[-2], ("sync",))
        boot_offs = set()
        for p in plan.parts:
            boot_offs.add(p.offset)
            if p.fat_type == 32:
                boot_offs |= {p.offset + n * SECTOR for n in (1, 2, 6, 7, 8)}
        kinds = []
        for e in log[3:-2]:
            if e[0] == "zero":
                kinds.append("zero")
            elif e[0] == "write":
                kinds.append("boot" if e[1] in boot_offs else "meta")
        self.assertEqual(kinds, sorted(kinds, key=["zero", "meta", "boot"].index))
        self.assertEqual(kinds.count("boot"), len(boot_offs))
        self.assertIn("meta", kinds)
        self.assertEqual(log[0][1], sum(len(e[2]) for e in log if e[0] == "write") +
                         sum(e[2] for e in log if e[0] == "zero"))

    def test_zero_images_flag(self):
        def zero_bytes(plan):
            return sum(ln for _, ln in plan.parts[2].builder.render()[1])
        on = zero_bytes(self.small_plan(zero_images=True))
        off = zero_bytes(self.small_plan(zero_images=False))
        plan = self.small_plan()
        slots = sum(k.slots * k.slot_bytes for k in plan.image_kinds)
        self.assertGreaterEqual(on - off, slots)
        # Text slots are always zero filled.
        self.assertEqual(sum(ln for _, ln in self.small_plan(zero_images=False).parts[1]
                             .builder.render()[1]),
                         sum(ln for _, ln in plan.parts[1].builder.render()[1]))

    # -- pad file -----------------------------------------------------------------------
    def test_alignment_gaps_belong_to_pad(self):
        path = os.path.join(self.tmp, "c.img")
        plan = self.small_plan()
        t = prep.ImageTarget(path, plan.card_bytes)
        try:
            prep.write_card(plan, t)
        finally:
            t.close()
        card = read_card.Card(path)
        try:
            for idx in (2, 3):
                v = card.vols[idx]
                pad = v.lookup("/ALIGNPAD.SYS")
                self.assertIsNotNone(pad)
                self.assertEqual(pad.attr & 0x07, 0x07)            # read only, hidden, system
                slot_cl = set()
                for k in card.kinds[idx]:
                    for e in card.slot_entries(idx, k).values():
                        slot_cl |= set(v.file_clusters(e))
                free = [c for c in range(2, v.clusters + 2) if v.fat[c] == 0]
                # Every free cluster lies after the last slot, starting on a 4 MiB boundary.
                self.assertGreater(min(free), max(slot_cl))
                self.assertEqual(v.cluster_offset(min(free)) % (4 * MIB), 0)
                self.assertEqual(free, list(range(min(free), v.clusters + 2)))
                pad_cl = set(v.file_clusters(pad))
                self.assertFalse(pad_cl & slot_cl)
                self.assertEqual(v.free_count(), plan.parts[idx - 1].builder.free_clusters)
        finally:
            card.close()

    # -- manifests ------------------------------------------------------------------------
    def test_manifest_parse(self):
        text = "kind=roi dir=roi slots=5 bytes=16384\r\nkind=raw dir=raw slots=2 " \
               "bytes=262144 ext=jpg\r\n\r\n"
        ks = read_card.parse_manifest(text, "jpg")
        self.assertEqual([(k.name, k.slots, k.ext) for k in ks],
                         [("roi", 5, "jpg"), ("raw", 2, "jpg")])
        self.assertEqual(read_card.parse_manifest("kind=data dir=log/data slots=3 bytes=4096\r")
                         [0].ext, "txt")
        self.assertEqual(read_card.parse_manifest("kind=x dir=x slots=1 bytes=4096\n", "jpg")
                         [0].slot_path(7), "/x/000/000007.jpg")

    # -- device safety ------------------------------------------------------------------
    def fake_sys(self, name, files):
        root = os.path.join(self.tmp, "sys")
        for rel, val in files.items():
            p = os.path.join(root, "class", "block", name, rel)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "w") as f:
                f.write(val + "\n")
        os.makedirs(os.path.join(root, "class", "block", name), exist_ok=True)
        return root

    def fake_dev(self, name):
        path = os.path.join(self.tmp, name)
        with open(path, "wb") as f:
            f.truncate(8 * MIB)
        return path

    def mounts(self, *lines):
        p = os.path.join(self.tmp, "mounts")
        with open(p, "w") as f:
            f.write("".join(line + "\n" for line in lines))
        return p

    def test_mmcblk_needs_sd_type(self):
        dev = self.fake_dev("mmcblk0")
        m = self.mounts("proc /proc proc rw 0 0")
        sysr = self.fake_sys("mmcblk0", {"removable": "0", "device/type": "MMC"})
        with self.assertRaisesRegex(prep.PrepError, "type 'MMC', not an SD card"):
            prep.check_device_safe(dev, False, sysr, m)
        prep.check_device_safe(dev, True, sysr, m)                 # --allow-fixed
        shutil.rmtree(sysr)
        sysr = self.fake_sys("mmcblk0", {"removable": "0", "device/type": "SD"})
        prep.check_device_safe(dev, False, sysr, m)
        shutil.rmtree(sysr)
        sysr = self.fake_sys("mmcblk0", {"removable": "0"})
        with self.assertRaisesRegex(prep.PrepError, "not an SD card"):
            prep.check_device_safe(dev, False, sysr, m)

    def test_removable_mounted_and_partition(self):
        dev = self.fake_dev("sdz")
        sysr = self.fake_sys("sdz", {"removable": "1", "sdz1/partition": "1"})
        prep.check_device_safe(dev, False, sysr, self.mounts("%sz1 /mnt vfat rw 0 0" % dev,
                                                             "tmpfs /tmp tmpfs rw 0 0"))
        with self.assertRaisesRegex(prep.PrepError, "is mounted"):
            prep.check_device_safe(dev, False, sysr, self.mounts("%s1 /media/x vfat rw 0 0"
                                                                 % dev))
        fixed = self.fake_sys("sdy", {"removable": "0"})
        with self.assertRaisesRegex(prep.PrepError, "does not look like a removable"):
            prep.check_device_safe(self.fake_dev("sdy"), False, fixed, self.mounts())
        part = self.fake_sys("sdz1", {"partition": "1"})
        with self.assertRaisesRegex(prep.PrepError, "is a partition"):
            prep.check_device_safe(self.fake_dev("sdz1"), False, part, self.mounts())

    def test_device_identity(self):
        sysr = self.fake_sys("sdz", {"size": "3842048", "removable": "1",
                                     "device/vendor": "Generic", "device/model": "SD Reader",
                                     "sdz1/partition": "1", "sdz1/size": "131072"})
        # A USB reader: serial and product live on the USB device two levels up.
        usb = os.path.join(self.tmp, "usbdev")
        os.makedirs(os.path.join(usb, "host0", "target0"))
        for n, v in (("serial", "ABC123"), ("product", "Card Reader")):
            with open(os.path.join(usb, n), "w") as f:
                f.write(v + "\n")
        devdir = os.path.join(sysr, "class", "block", "sdz", "device")
        for n in os.listdir(devdir):
            shutil.move(os.path.join(devdir, n), os.path.join(usb, "host0", "target0", n))
        os.rmdir(devdir)
        os.symlink(os.path.join(usb, "host0", "target0"), devdir)
        ident = dict(prep.device_identity("/dev/sdz", sysr))
        self.assertEqual(ident["size"], "1967128576 bytes (1.83 GiB)")
        self.assertEqual(ident["vendor"], "Generic")
        self.assertEqual(ident["model"], "SD Reader")
        self.assertEqual(ident["serial"], "ABC123")
        self.assertEqual(ident["usb product"], "Card Reader")
        self.assertEqual(ident["removable"], "yes")
        self.assertEqual(ident["partitions"], "sdz1 64 MiB")
        mmc = dict(prep.device_identity("/dev/mmcblk1", self.fake_sys(
            "mmcblk1", {"device/type": "SD", "device/name": "SD02G", "device/serial": "0x1234",
                        "device/manfid": "0x000003"})))
        self.assertEqual((mmc["name"], mmc["serial"], mmc["type"]), ("SD02G", "0x1234", "SD"))

    def test_existing_layout(self):
        path = os.path.join(self.tmp, "c.img")
        plan = self.small_plan()
        t = prep.ImageTarget(path, plan.card_bytes)
        try:
            prep.write_card(plan, t)
        finally:
            t.close()
        with open(path, "rb") as f:
            def read(off, n):
                f.seek(off)
                return f.read(n)
            lines = prep.existing_layout(read)
        self.assertEqual(len(lines), 3)
        self.assertIn("FAT16 label 'AIOTE_RO'", lines[0])
        self.assertIn("FAT32 label 'AIOTE_IMG'", lines[2])
        self.assertIn("no partition table", prep.existing_layout(lambda o, n: bytes(n))[0])
        # A GPT disk (protective MBR + header + one named entry).
        gpt = bytearray(64 * 1024)
        gpt[0:512] = fatfs.build_mbr([(0xEE, 1, 100000)], 1)
        gpt[512:520] = b"EFI PART"
        struct.pack_into("<QII", gpt, 512 + 72, 2, 4, 128)
        struct.pack_into("<16s16sQQ", gpt, 1024, b"\x01" * 16, b"\x02" * 16, 2048, 4095)
        gpt[1024 + 56:1024 + 56 + 10] = "boot".encode("utf-16-le") + b"\0\0"
        lines = prep.existing_layout(lambda o, n: bytes(gpt[o:o + n]))
        self.assertEqual(lines, ["GPT partition 1: 1 MiB, name 'boot'"])

    def test_confirm_device(self):
        dev = self.fake_dev("sdz")

        class T:
            path, size = dev, 8 * MIB

            def read(s, off, n):
                return bytes(n)

        class In(io.StringIO):
            def __init__(s, text, tty):
                super().__init__(text)
                s._tty = tty

            def isatty(s):
                return s._tty

        out = io.StringIO()
        prep.confirm_device(T(), None, [("vendor", "ACME")], In("sdz\n", True), out)
        self.assertIn("vendor       ACME", out.getvalue())
        self.assertIn("Type the device name (sdz)", out.getvalue())
        prep.confirm_device(T(), None, (), In(dev + "\n", True), io.StringIO())
        with self.assertRaisesRegex(prep.PrepError, "not confirmed"):
            prep.confirm_device(T(), None, (), In("yes\n", True), io.StringIO())
        with self.assertRaisesRegex(prep.PrepError, "--expect-size BYTES"):
            prep.confirm_device(T(), None, (), In("", False), io.StringIO())
        prep.confirm_device(T(), 8 * MIB, (), In("", False), io.StringIO())
        with self.assertRaisesRegex(prep.PrepError, "does not match"):
            prep.confirm_device(T(), 8 * MIB + 512, (), In("sdz\n", True), io.StringIO())

    def test_close_drops_cache_and_warns(self):
        dev = self.fake_dev("sdz")
        calls, warnings = [], []

        def ioctl(fd, req):
            calls.append(req)
            if req == prep.BLKRRPART:
                raise OSError(16, "Device or resource busy")

        t = prep.DeviceTarget(dev, quiet=True)
        t.is_block = True
        t.ioctl = ioctl
        t.warn = warnings.append
        t.write(0, b"x" * SECTOR)
        t.close()
        self.assertEqual(calls, [prep.BLKFLSBUF, prep.BLKRRPART])
        self.assertEqual(len(warnings), 1)
        self.assertIn("partprobe", warnings[0])
        # No BLKFLSBUF: say so (the regular-file path drops the cache with posix_fadvise).
        calls.clear()
        warnings.clear()

        def no_flush(fd, req):
            calls.append(req)
            if req == prep.BLKFLSBUF:
                raise OSError(25, "Inappropriate ioctl")

        t = prep.DeviceTarget(dev, quiet=True)
        t.is_block = True
        t.ioctl = no_flush
        t.warn = warnings.append
        t.close()
        self.assertEqual(calls, [prep.BLKFLSBUF, prep.BLKRRPART])
        self.assertEqual(len(warnings), 1)
        self.assertIn("BLKFLSBUF", warnings[0])

    # -- --from-old-card ----------------------------------------------------------------
    OLD_FILES = {
        "config/config.ini": b"[Digits]\nModel = /config/dig-cont.tflite\n",
        "config/ref0.jpg": b"\xff\xd8ref0", "config/ref1_org.jpg": b"\xff\xd8ref1",
        "config/reference.jpg": b"\xff\xd8refimg", "config/align.txt": b"align",
        "config/prevalue.ini": b"main 123.4", "config/certs/ca.crt": b"CA",
        "config/certs/client/key.pem": b"KEY", "config/dig-cont.tflite": b"TFL3model",
        "config/notes.txt": b"junk", "config/img_tmp/raw.jpg": b"junk",
        "config/config.ini.bak": b"junk",
        "wlan.ini": b'ssid = "home"\n', "log/message/log_2026-12-01.txt": b"old log",
        "html/index.html": b"old html", "img_tmp/x.jpg": b"junk",
    }
    WANT_SEED = {"config.ini", "ref0.jpg", "ref1_org.jpg", "reference.jpg", "align.txt",
                 "prevalue.ini", "certs/ca.crt", "certs/client/key.pem"}

    def old_card_image(self, mbr=True, upper=False):
        sectors = 64 * MIB // SECTOR
        first = 8192 if mbr else 0
        geo = FatGeometry(16, sectors, 4096, 1 * MIB, hidden_sectors=first)
        b = fatfs.FatBuilder(geo, "OLDCARD", 7, 0)
        for rel, data in self.OLD_FILES.items():
            if upper and rel in ("config/config.ini", "wlan.ini"):
                rel = rel.upper()
            b.add_file(rel, data=data)
        b.layout()
        path = os.path.join(self.tmp, "old_%d_%d.img" % (mbr, upper))
        with open(path, "wb") as f:
            f.truncate((first + sectors) * SECTOR)
            if mbr:
                f.write(fatfs.build_mbr([(0x0C, first, sectors)], 9))
            w, _ = b.render()
            for off, data in w:
                f.seek(first * SECTOR + off)
                f.write(data)
        return path

    def check_seed(self, img, upper=False):
        card = read_card.Card(img)
        try:
            v = card.vols[1]
            seed = {p[len("/config_seed/"):] for p, e in v.walk() if not e.is_dir and
                    p.startswith("/config_seed/")}
            self.assertEqual(seed, self.WANT_SEED)
            self.assertEqual(v.read_path("/config_seed/config.ini"),
                             self.OLD_FILES["config/config.ini"])
            # wlan.ini (passwords) never goes to the read-only partition 1: it is put at the top
            # of partition 2 (/sdcard/wlan.ini), which the firmware imports and then deletes
            self.assertEqual(card.vols[2].read_path("/wlan.ini"), self.OLD_FILES["wlan.ini"])
            self.assertEqual(v.read_path("/config_seed/certs/client/key.pem"), b"KEY")
            self.assertEqual(v.read_path("/models/dig-cont.tflite"), b"TFL3model")
            if not upper:
                names = {e.name for e in v.listdir(v.lookup("/config_seed").first_cluster)}
                self.assertIn("ref1_org.jpg", names)
        finally:
            card.close()

    def cli(self, *args):
        return subprocess.run([sys.executable, os.path.join(HERE, "prepare_sdcard.py")] +
                              list(args), capture_output=True, text=True,
                              stdin=subprocess.DEVNULL)

    def test_from_old_card_image(self):
        for mbr, upper in ((True, False), (False, False), (True, True)):
            old = self.old_card_image(mbr, upper)
            out = os.path.join(self.tmp, "new_%d_%d.img" % (mbr, upper))
            r = self.cli("--size", "1GB", "--from-old-card", old, out)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("not copied: ", r.stdout)
            self.assertIn("config/notes.txt", r.stdout)
            self.check_seed(out, upper)

    def test_from_old_card_dir(self):
        root = os.path.join(self.tmp, "oldroot")
        for rel, data in self.OLD_FILES.items():
            p = os.path.join(root, rel)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "wb") as f:
                f.write(data)
        out = os.path.join(self.tmp, "new.img")
        r = self.cli("--size", "1GB", "--from-old-card", root, out, "-q")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.check_seed(out)
        r = self.cli("--size", "1GB", "--from-old-card", os.path.join(root, "config"),
                     os.path.join(self.tmp, "x.img"), "-q")
        self.assertIn("has no config/ folder", r.stderr)
        r = self.cli("--size", "1GB", "--from-old-card", root, "--config-dir", root,
                     os.path.join(self.tmp, "y.img"), "-q")
        self.assertIn("not both", r.stderr)
        os.remove(os.path.join(root, "config", "config.ini"))
        r = self.cli("--size", "1GB", "--from-old-card", root, os.path.join(self.tmp, "z.img"),
                     "-q")
        self.assertIn("no config/config.ini", r.stderr)

    def test_config_dir_wlan_goes_to_partition_2(self):
        cfg = os.path.join(self.tmp, "cfgdir")
        os.makedirs(cfg)
        files = {"config.ini": b"[Digits]\n", "WLAN.INI": b'ssid = "x"\n', "wlan.ini.bak": b"old"}
        for n, data in files.items():
            with open(os.path.join(cfg, n), "wb") as f:
                f.write(data)
        out = os.path.join(self.tmp, "cfg.img")
        r = self.cli("--size", "1GB", "--config-dir", cfg, out, "-q")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        card = read_card.Card(out)
        try:
            v = card.vols[1]
            seed = {p for p, e in v.walk() if not e.is_dir and p.startswith("/config_seed/")}
            self.assertEqual(seed, {"/config_seed/config.ini"})
            self.assertEqual(card.vols[2].read_path("/wlan.ini"), files["WLAN.INI"])
        finally:
            card.close()

    # -- test infrastructure ------------------------------------------------------------
    def test_host_fatfs_skip_reason(self):
        missing = os.path.join(self.tmp, "nowhere")
        reason = host_fatfs_skip_reason([missing], cc="gcc")
        self.assertIn("set FATFS_SRC", reason)
        self.assertIn(missing, reason)
        self.assertIn(DEFAULT_FATFS_SRC, fatfs_src_candidates())
        if os.path.isfile(os.path.join(DEFAULT_FATFS_SRC, "ff.c")):
            self.assertEqual(fatfs_src([missing, DEFAULT_FATFS_SRC]), DEFAULT_FATFS_SRC)
            self.assertEqual(host_fatfs_skip_reason([DEFAULT_FATFS_SRC], cc=""),
                             "no C compiler (gcc or cc) on PATH")


if __name__ == "__main__":
    unittest.main()
