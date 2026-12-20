"""Card image tests for prepare_sdcard.py and read_card.py.

Run: cd tools/sdcard && python3 -m unittest
Builds sparse 2 GB and 8 GB images in a temp directory (a few MB of real disk each).

Independent cross-checks, used when available:
  * ESP-IDF's own FatFS (ff.c) compiled for the host (needs gcc and an ESP-IDF tree: set
    FATFS_SRC or IDF_PATH, or keep esp-idf next to the repo). It mounts every partition both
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
from fatfs import MIB, SECTOR, FatVolume  # noqa: E402

REPO = os.path.normpath(os.path.join(HERE, "..", ".."))
SD_CARD = os.path.join(REPO, "sd-card")


def fatfs_src():
    cands = [os.environ.get("FATFS_SRC")]
    if os.environ.get("IDF_PATH"):
        cands.append(os.path.join(os.environ["IDF_PATH"], "components", "fatfs", "src"))
    cands += [os.path.join(REPO, "..", "esp-idf", "components", "fatfs", "src"),
              os.path.expanduser("~/esp/esp-idf/components/fatfs/src")]
    for c in cands:
        if c and os.path.isfile(os.path.join(c, "ff.c")):
            return c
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
            self.skipTest("ESP-IDF FatFS source or gcc not available")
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
        self.assertEqual(counts[1], 97)
        self.assertEqual(counts[2], roi.slots + raw.slots + 1)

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

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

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
                              list(args), capture_output=True, text=True)

    def test_device_path_zero_fills(self):
        dev = os.path.join(self.tmp, "fake_card")
        size = 420 * MIB
        chunk = b"\xa5" * MIB
        with open(dev, "wb") as f:
            for _ in range(size // MIB):
                f.write(chunk)
        args = ["--device", dev, "--log-mib", "64", "--text", "message=8x4MiB",
                "--text", "data=8x1MiB", "--text", "images=8x1MiB", "--img-free-mib", "8",
                "-q"]
        r = self.cli(*args)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("--yes-really-erase", r.stderr)
        r = self.cli(*(args + ["--yes-really-erase"]))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(read_card.verify_path(dev, deep=True, quiet=True), [])
        card = read_card.Card(dev)
        try:
            for idx in (2, 3):
                v = card.vols[idx]
                for k in card.kinds[idx]:
                    for s, e in card.slot_entries(idx, k).items():
                        data = v.read_file(e)
                        self.assertEqual(data.count(0), len(data), "%s %d" % (k.name, s))
            self.assertEqual(card.vols[3].cluster_bytes, 4096)  # small P3 falls back
            gpt = card.f
            gpt.seek(SECTOR)
            self.assertEqual(gpt.read(4 * MIB - SECTOR).count(0), 4 * MIB - SECTOR)
        finally:
            card.close()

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


if __name__ == "__main__":
    unittest.main()
