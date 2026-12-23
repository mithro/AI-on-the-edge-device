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
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import cardfmt  # noqa: E402
import fatfs  # noqa: E402
import prepare_sdcard as prep  # noqa: E402
import read_card  # noqa: E402
from fatfs import MIB, SECTOR, FatGeometry, FatVolume, ceil_div  # noqa: E402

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


def fw_write_image(img, path, jpeg, unix_time):
    """Like PreallocImageStore::save(): the JPEG from the slot's start in whole sectors, then
    the 20-byte trailer (AIMG, length, time, CRC-32) at the end of the last sector written
    (one more sector when the JPEG's last sector has no room), the rest of it zero."""
    off, size = slot_extent(img, 3, path)
    nsec = (len(jpeg) + 20 + SECTOR - 1) // SECTOR
    assert nsec * SECTOR <= size
    buf = bytearray(nsec * SECTOR)
    buf[:len(jpeg)] = jpeg
    buf[-20:] = b"AIMG" + struct.pack("<IqI", len(jpeg), unix_time, zlib.crc32(jpeg))
    with open(img, "r+b") as f:
        f.seek(off)
        f.write(buf)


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
        # Partition 2: 256 MiB, or more when the automatically sized image index needs it.
        p2 = parts[1]["sector_count"] * SECTOR
        self.assertEqual(p2, self.plan.parts[1].size)
        self.assertGreaterEqual(p2, max(256 * MIB, prep._log_mib_for(self.plan.text_kinds) * MIB))
        self.assertLess(p2, max(256 * MIB, prep._log_mib_for(self.plan.text_kinds) * MIB) +
                        32 * MIB)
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
        idx = self.index_kind()
        self.assertEqual(p2, "kind=message dir=log/message slots=32 bytes=4194304 ext=txt\n"
                             "kind=data dir=log/data slots=32 bytes=1048576 ext=txt\n"
                             "kind=images dir=log/images slots=%d bytes=%d ext=txt\n"
                             % (idx.slots, idx.slot_bytes))
        lines = p3.splitlines()
        roi, raw = self.plan.image_kinds
        # The index (images=auto) keeps a line for every image the slots hold: at the expected
        # 12 roi images every 5 minutes, plus headroom, today and tomorrow; and a day of lines
        # at 1-minute rounds (13 images, about 70 bytes a line) fits one slot.
        days = max(roi.slots / (12 * 288.0), raw.slots / 288.0)
        self.assertGreaterEqual(idx.slots, days * 1.25 + 2)
        self.assertLessEqual(idx.slots, days * 1.25 + 3)
        self.assertGreaterEqual(idx.slot_bytes, 13 * 1440 * 80 + 512)
        self.assertEqual(idx.slot_bytes % 4096, 0)
        self.assertEqual(cardfmt.parse_manifest(p2, "txt")[2].slots, idx.slots)
        self.assertEqual(lines, ["kind=roi dir=roi slots=%d bytes=16384 ext=jpg" % roi.slots,
                                 "kind=raw dir=raw slots=%d bytes=262144 ext=jpg" % raw.slots])
        return roi.slots, raw.slots

    def index_kind(self):
        idx = [k for k in self.plan.text_kinds if k.name == "images"]
        self.assertEqual(len(idx), 1)
        self.assertTrue(idx[0].auto)
        return idx[0]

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
        self.assertEqual(len(slots2), 64 + self.index_kind().slots)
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
                    self.assertEqual(e.filesize, sum(len(k.manifest_line())
                                                     for k in self.plan.text_kinds))
                    for kind, nslots in (("MESSAGE", 32), ("DATA", 32),
                                         ("IMAGES", self.index_kind().slots)):
                        for slot in range(nslots):
                            ent = pf.root_dir.get_entry("LOG/%s/SLOT_%02d.TXT" % (kind, slot))
                            chain = list(pf.get_cluster_chain(ent.get_cluster()))
                            self.assertEqual(len(chain) * pf.bytes_per_cluster, ent.filesize)
                            self.assertEqual(chain, list(range(chain[0],
                                                               chain[0] + len(chain))))
        roi, raw = self.plan.image_kinds
        self.assertEqual(counts[1], 64 + self.index_kind().slots + 2)  # + manifest, ALIGNPAD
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
        fw_write_image(img, "/raw/000/000000.jpg", raw0, t0)
        fw_write_image(img, "/roi/000/000000.jpg", roi0, t0)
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
        fw_write_image(img, "/roi/000/000002.jpg", a, t + 10 ** 6)
        fw_append_text(img, 2, "/log/images/slot_03.txt", hdr % ("2026-12-20", "images") +
                       "%d,roi,2,%d,old.jpg\n" % (t + 10 ** 6, len(a)))
        fw_write_image(img, "/roi/000/000002.jpg", b, t - 86400 * 400)
        fw_write_image(img, "/roi/000/000003.jpg", c, t + 600)
        fw_write_image(img, "/roi/000/000003.jpg", d, t - 86400 * 400)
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

    def test_extract_needs_empty_folder(self):
        rng = random.Random(3)
        img = self.fresh("outdir.img")
        hdr = "# aiote slot day=%s kind=%s\n"
        t0 = 1797840000                                    # 2026-12-21 08:00 UTC
        roi0 = fake_jpeg(rng, 3000)
        fw_write_image(img, "/roi/000/000000.jpg", roi0, t0)
        fw_append_text(img, 2, "/log/images/slot_01.txt", hdr % ("2026-12-21", "images") +
                       "%d,roi,0,%d,a.jpg\n" % (t0, len(roi0)))
        fw_append_text(img, 2, "/log/message/slot_01.txt",
                       hdr % ("2026-12-21", "message") + "hello\n")
        out = os.path.join(self.tmp, "out_twice")
        card = read_card.Card(img)
        try:
            read_card.extract(card, out)
            first = sorted(os.path.relpath(os.path.join(d, n), out)
                           for d, _, ns in os.walk(out) for n in ns)
            # A second extract into the same folder would add _slotNN / _sNNNNNN copies.
            with self.assertRaisesRegex(read_card.FatError, "not empty.*--force"):
                read_card.extract(card, out)
            with open(os.path.join(out, "keep.txt"), "w") as f:
                f.write("mine")
            with open(os.path.join(out, "images", "roi", "stale.jpg"), "w") as f:
                f.write("old")
            read_card.extract(card, out, force=True)
            again = sorted(os.path.relpath(os.path.join(d, n), out)
                           for d, _, ns in os.walk(out) for n in ns)
        finally:
            card.close()
        self.assertIn("images/roi/20261221T080000Z_a.jpg", first)
        self.assertIn("logs/message/2026-12-21.txt", first)
        self.assertEqual(again, sorted(first + ["keep.txt"]))
        r = subprocess.run([sys.executable, os.path.join(HERE, "read_card.py"), "extract",
                            img, out], capture_output=True, text=True)
        self.assertEqual(r.returncode, 1)
        self.assertIn("is not empty", r.stderr)
        r = subprocess.run([sys.executable, os.path.join(HERE, "read_card.py"), "extract",
                            "--force", img, out], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)

    def extract_summary(self, img, name):
        out = os.path.join(self.tmp, name)
        card = read_card.Card(img)
        try:
            summary = read_card.extract(card, out)
        finally:
            card.close()
        return out, summary

    def test_image_rewritten_after_its_index_line(self):
        # A power cut lost the index lines of newer images: each slot now holds an image other
        # than the one its newest index line names. Extract must skip it, as the firmware's
        # read() does, not cut the new image to the old length.
        rng = random.Random(3)
        img = self.fresh("trailer.img")
        hdr = "# aiote slot day=%s kind=%s\n"
        t = 1797840000
        olds = [fake_jpeg(rng, n) for n in (3000, 9000, 5000, 7000)]
        news = [fake_jpeg(rng, n) for n in (9000, 3000, 5000, 7000)]
        lines = ""
        for i, (a, b) in enumerate(zip(olds, news)):
            path = "/roi/000/%06d.jpg" % i
            fw_write_image(img, path, a, t)
            lines += "%d,roi,%d,%d,old%d.jpg\n" % (t, i, len(a), i)
            fw_write_image(img, path, b, t + 300)          # its index line was lost
        # Slot 3: the trailer is right but the image was torn (data not what the CRC says).
        off, _ = slot_extent(img, 3, "/roi/000/000003.jpg")
        with open(img, "r+b") as f:
            f.seek(off + 1000)
            f.write(b"torn")
        lines = lines.replace("%d,roi,3,%d" % (t, len(olds[3])),
                              "%d,roi,3,%d" % (t + 300, len(news[3])))
        # Slot 4: fine, for contrast.
        good = fake_jpeg(rng, 4000)
        fw_write_image(img, "/roi/000/000004.jpg", good, t)
        lines += "%d,roi,4,%d,good.jpg\n" % (t, len(good))
        fw_append_text(img, 2, "/log/images/slot_01.txt", hdr % ("2026-12-21", "images") + lines)
        out, summary = self.extract_summary(img, "out_trailer")
        self.assertEqual(os.listdir(os.path.join(out, "images", "roi")),
                         ["20261221T080000Z_good.jpg"], summary)
        self.assertIn("4 image(s) skipped", summary)
        self.assertIn("roi slot 0 (old0.jpg, 2026-12-21T08:00:00Z): no image trailer", summary)
        self.assertIn("roi slot 1 (old1.jpg, 2026-12-21T08:00:00Z): CRC-32 does not match",
                      summary)
        self.assertIn("roi slot 2 (old2.jpg, 2026-12-21T08:00:00Z): trailer time %d, index "
                      "time %d" % (t + 300, t), summary)
        self.assertIn("roi slot 3 (old3.jpg, 2026-12-21T08:05:00Z): CRC-32 does not match",
                      summary)

    def test_text_holes(self):
        # Card faults leave zeroed sectors (or NUL runs) inside the text. The firmware skips
        # them and finds the end past them; so must extract and verify --deep.
        img = self.fresh("holes.img")
        path = "/log/message/slot_01.txt"
        hdr = "# aiote slot day=2026-12-21 kind=message\n"
        lines = ["2026-12-21T08:%02d:%02d INF line %d %s" % (i // 60 % 60, i % 60, i, "y" * 40)
                 for i in range(289)]
        fw_append_text(img, 2, path, hdr + "".join(ln + "\n" for ln in lines))
        off, _ = slot_extent(img, 2, path)
        with open(img, "r+b") as f:
            f.seek(off + 10 * SECTOR)
            f.write(bytes(SECTOR))
            f.seek(off + 20 * SECTOR + 7)
            f.write(bytes(30))
            f.seek(off)
            raw = f.read(100 * SECTOR)
        out, summary = self.extract_summary(img, "out_holes")
        with open(os.path.join(out, "logs", "message", "2026-12-21.txt"), "rb") as f:
            got = f.read()
        self.assertEqual(got, raw.rstrip(b"\0").replace(b"\0", b""))
        intact = [ln for ln in lines if (ln + "\n").encode() in got]
        self.assertGreaterEqual(len(intact), 278)   # all but the lines the holes hit
        self.assertTrue(got.endswith((lines[-1] + "\n").encode()))
        self.assertIn("2 hole(s) skipped", summary)
        self.assertEqual(read_card.verify_path(img, deep=True, quiet=True), [])
        r = subprocess.run([sys.executable, os.path.join(HERE, "read_card.py"), "verify",
                            "--deep", img], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertIn("note: %s: 2 hole(s) of NUL bytes" % path, r.stdout)
        self.assertEqual(r.stdout.count("hole(s)"), 1, r.stdout)   # empty slots have none

    def test_text_end_like_firmware(self):
        # An unfinished last line is not read (the firmware's end is after the last '\n'), and
        # text beyond a zero run longer than the end search looks past is not either; verify
        # --deep reports that text.
        img = self.fresh("tail.img")
        path = "/log/message/slot_02.txt"
        hdr = "# aiote slot day=2026-12-22 kind=message\n"
        fw_append_text(img, 2, path, hdr + "complete\nunfinish")
        out, summary = self.extract_summary(img, "out_tail")
        with open(os.path.join(out, "logs", "message", "2026-12-22.txt"), "rb") as f:
            self.assertEqual(f.read(), (hdr + "complete\n").encode())
        self.assertIn("unfinished last line of 8 bytes not extracted", summary)
        self.assertEqual(read_card.verify_path(img, deep=True, quiet=True), [])
        off, _ = slot_extent(img, 2, path)
        with open(img, "r+b") as f:
            f.seek(off + 100 * SECTOR)
            f.write(b"stray\n")
        probs = read_card.verify_path(img, deep=True, quiet=True)
        self.assertEqual(len(probs), 1, probs)
        self.assertIn("%s: non-zero data at offset %d" % (path, 100 * SECTOR), probs[0])

    def test_index_lines_like_firmware(self):
        rng = random.Random(4)
        img = self.fresh("index.img")
        hdr = "# aiote slot day=%s kind=%s\n"
        t = 1797840000
        big = fake_jpeg(rng, 16384 - 20)               # the largest a 16 KiB slot takes
        fw_write_image(img, "/roi/000/000000.jpg", big, t)
        a = fake_jpeg(rng, 2000)
        fw_write_image(img, "/roi/000/000001.jpg", a, t)
        fw_append_text(img, 2, "/log/images/slot_01.txt", hdr % ("2026-12-21", "images") +
                       "%d,roi,0,%d,max.jpg\n" % (t, len(big)) +
                       "%d,roi,1,%d,a.jpg\n" % (t, len(a)) +
                       # cut short by a write failure: the firmware ignores it, so the line
                       # before stays the newest for slot 1
                       "%d,roi,1,%d,b.jp#TRUNC\n" % (t + 60, len(a)) +
                       "%d,roi,2,%d,toolong.jpg\n" % (t, 16384 - 19) +
                       " %d,roi,3,100,space.jpg\n" % t)
        out, summary = self.extract_summary(img, "out_index")
        got = sorted(os.listdir(os.path.join(out, "images", "roi")))
        self.assertEqual(got, ["20261221T080000Z_a.jpg", "20261221T080000Z_max.jpg"], summary)
        with open(os.path.join(out, "images", "roi", "20261221T080000Z_max.jpg"), "rb") as f:
            self.assertEqual(f.read(), big)
        self.assertIn("roi slot 2: length 16365 does not fit the slot (4..16364)", summary)
        self.assertIn("2 index line(s) ignored", summary)
        self.assertIn("#TRUNC", summary)

    def patch_manifest(self, img, part, path, kind, old, new_text):
        """Rewrite one manifest line in place (same length, padded with spaces)."""
        card = read_card.Card(img)
        try:
            v = card.vols[part]
            e = v.lookup(path)
            off, _, _ = v.extent(e)
            base = v.offset + off
            text = v.read_file(e)
        finally:
            card.close()
        line = [ln for ln in text.split(b"\n") if ln.startswith(b"kind=" + kind + b" ")][0]
        new = line.replace(old, new_text).ljust(len(line))
        self.assertEqual(len(new), len(line))
        with open(img, "r+b") as f:
            f.seek(base)
            f.write(text.replace(line, new))

    def test_verify_firmware_store_limits(self):
        # A line without ext= takes the manifest's default ext (jpg on partition 3) and its caps
        # before they are checked, as the firmware does: a slot over 8 MiB rejects the whole
        # image manifest (no image kind at all), not just that kind.
        img = self.fresh("limits.img")
        self.patch_manifest(img, 3, "/manifest.txt", b"raw", b"bytes=262144 ext=jpg",
                            b"bytes=16777216")
        probs = read_card.verify_path(img, quiet=True)
        self.assertTrue(any("partition 3: manifest: manifest line 2: bad image slot size: the "
                            "firmware rejects the whole image manifest" in p
                            for p in probs), probs)
        card = read_card.Card(img)
        try:
            self.assertNotIn(3, card.kinds)
        finally:
            card.close()

    def test_verify_text_slot_below_4k(self):
        # The same for the log manifest (default txt): a 2 KiB text slot without ext= is under
        # the firmware's 4096-byte minimum, so it keeps no text log at all (nor images: the
        # index is a text log).
        img = self.fresh("small_text.img")
        self.patch_manifest(img, 2, "/log/manifest.txt", b"data", b"bytes=65536 ext=txt",
                            b"bytes=2048")
        probs = read_card.verify_path(img, quiet=True)
        self.assertTrue(any("partition 2: manifest: manifest line 2: bad text slot size: the "
                            "firmware rejects the whole log manifest: no text log of any kind"
                            in p for p in probs), probs)
        with self.assertRaisesRegex(read_card.FatError, "bad text slot size"):
            read_card.parse_manifest("kind=data dir=log/data slots=4 bytes=2048\n", "txt")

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
        fw_write_image(img, "/roi/000/000000.jpg", old, t0)
        fw_write_image(img, "/roi/000/000000.jpg", new, t0 + 1800)
        roi1 = fake_jpeg(rng, 5000)
        fw_write_image(img, "/roi/000/000001.jpg", roi1, t0)
        fw_write_image(img, "/raw/000/000000.jpg", raw0, t0)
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


    def test_image_slots_back_to_back(self):
        # The firmware computes an image slot's sectors as first(0) + slot * stride
        # (prealloc_image.h, STORAGE_DESIGN.md "Slot sectors"): the tool must lay each kind's
        # slot files out back to back in slot order.
        card = read_card.Card(self.img)
        try:
            v = card.vols[3]
            for k in card.kinds[3]:
                n = ceil_div(k.slot_bytes, v.cluster_bytes)
                entries = card.slot_entries(3, k)
                self.assertEqual(len(entries), k.slots)
                first0 = entries[0].first_cluster
                for s_, e in entries.items():
                    self.assertEqual(e.first_cluster, first0 + s_ * n, k.slot_path(s_))
        finally:
            card.close()

    def test_verify_catches_slot_order(self):
        img2 = os.path.join(self.tmp, "swapped.img")
        subprocess.run(["cp", "--sparse=always", self.img, img2], check=True)
        card = read_card.Card(img2)
        try:
            v = card.vols[3]
            p3 = card.parts[2]["first_lba"] * SECTOR
            roi_dir = v.lookup("/roi/000")
            raw = v._dir_raw(roi_dir.first_cluster)
        finally:
            card.close()
        # Swap the start clusters of roi slots 3 and 4 in their directory entries: both stay
        # contiguous and the right size, only the order is broken.
        a, b = raw.find(b"000003  JPG"), raw.find(b"000004  JPG")
        self.assertGreaterEqual(a, 0)
        self.assertGreaterEqual(b, 0)
        base = p3 + v.cluster_offset(roi_dir.first_cluster)
        with open(img2, "r+b") as f:
            def fields(pos):
                f.seek(base + pos + 20)
                hi = f.read(2)
                f.seek(base + pos + 26)
                return hi, f.read(2)

            def put(pos, hi, lo):
                f.seek(base + pos + 20)
                f.write(hi)
                f.seek(base + pos + 26)
                f.write(lo)
            fa, fb = fields(a), fields(b)
            put(a, *fb)
            put(b, *fa)
        probs = read_card.verify_path(img2, quiet=True)
        self.assertTrue(any("not back to back in slot order" in p and "/roi/000/000003.jpg" in p
                            for p in probs), probs)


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
        # An ordinary file given as --device is overwritten in place only with --force.
        r = self.cli(*(args + ["--yes-really-erase", "--expect-size", str(size), "-q"]))
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("is an ordinary file, not a card device", r.stderr)
        self.assertIn("--force", r.stderr)
        with open(dev, "rb") as f:
            self.assertEqual(f.read(MIB), b"\xa5" * MIB)
        args.append("--force")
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
        r = self.cli("--size", "2GB", "--plan-only", "--text", "message=63x4MiB",
                     "--text", "images=1x4MiB", "-q")
        self.assertIn("the text slots need 256 MiB", r.stderr)
        self.assertIn("use --log-mib 2", r.stderr)
        r = self.cli("--size", "1GB", "--plan-only", "--image", "roi=16KiBx100000", "-q")
        self.assertIn("the fixed image slot counts (roi x100000) need", r.stderr)
        r = self.cli("--size", "2GB", "--plan-only", "--img-free-mib", "-1", "-q")
        self.assertIn("must not be negative", r.stderr)

    def test_firmware_caps(self):
        # Layouts the firmware would reject (manifest.cpp, storage_service.cpp) are refused.
        def err(*args):
            r = self.cli("--size", "2GB", "--plan-only", "-q", *args)
            self.assertNotEqual(r.returncode, 0, r.stdout)
            return r.stderr
        self.assertIn("raw: slot size 16 MiB is over the firmware's limit of 8 MiB",
                      err("--image", "raw=16MiB@25", "--image", "roi=16KiB@75"))
        self.assertIn("message: slot size 512 MiB is over the firmware's limit of 256 MiB",
                      err("--text", "message=1x512MiB", "--text", "images=1x1MiB"))
        self.assertIn("--text needs an 'images' kind",
                      err("--text", "message=4x1MiB", "--text", "data=4x1MiB"))
        self.assertIn("too small for a JPEG", err("--image", "roi=2KiBx10"))
        self.assertIn("at most 8 --text kinds",
                      err(*sum((["--text", "k%d=1x4KiB" % i] for i in range(8)),
                               ["--text", "images=1x4KiB"])))
        r = self.cli("--size", "2GB", "--plan-only", "-q", "--text", "images=8x1MiB")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("no 'message' text kind", r.stderr)
        self.assertIn("no 'data' text kind", r.stderr)
        r = self.cli("--size", "2GB", "--plan-only", "-q", "--image", "raw=8MiBx10")
        self.assertEqual(r.returncode, 0, r.stderr)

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

    # -- image index sizing (images=auto) --------------------------------------------------
    def test_size_index(self):
        roi = prep.ImageKind("roi", 16384, slots=34560)     # 10 days of 12 roi every 5 min
        raw = prep.ImageKind("raw", 262144, slots=2880)     # 10 days of 1 raw every 5 min
        slots, slot_bytes, days = prep.size_index([roi, raw])
        self.assertAlmostEqual(days, 10.0)
        self.assertEqual(slots, 13 + 2)                     # 10 days x 1.25, today, tomorrow
        self.assertEqual(slot_bytes, prep.ceil_div(512 + 13 * 1440 * 80, 65536) * 65536)
        # Fewer roi images per round: the same slots hold more days.
        self.assertEqual(prep.size_index([roi, raw], rois_per_round=6)[0], 25 + 2)
        # Raw slots last longest: they set the days.
        raw.slots = 28800
        self.assertAlmostEqual(prep.size_index([roi, raw])[2], 100.0)
        # Limits: at least 7 slots, at most the firmware's 400; 30 s rounds double the bytes.
        self.assertEqual(prep.size_index([prep.ImageKind("roi", 16384, slots=10)])[0], 7)
        self.assertEqual(prep.size_index([raw], round_minutes=60)[0], 400)
        self.assertGreater(prep.size_index([roi], min_round_minutes=0.5)[1],
                           2 * 12 * 1440 * 80)

    def test_auto_index_grows_partition_2(self):
        # Slow rounds (one an hour): a 1 GB card's image slots hold over 80 days, so the index
        # needs over 100 slots (names slot_100.txt and up) and partition 2 grows past 256 MiB
        # (which makes partition 3 a little smaller)...
        plan = prep.plan_card(10 ** 9, SD_CARD, round_minutes=60)
        idx = plan.text_kinds[2]
        self.assertEqual((idx.name, idx.auto), ("images", True))
        roi = plan.image_kinds[0]
        self.assertGreaterEqual(idx.slots, roi.slots / (12 * 24.0) * 1.25 + 2)
        self.assertGreater(idx.slots, 100)
        self.assertGreater(plan.parts[1].size, 256 * MIB)
        need = prep._log_mib_for(plan.text_kinds) * MIB
        self.assertGreaterEqual(plan.parts[1].size, need)
        self.assertLess(plan.parts[1].size, need + 8 * MIB)
        self.assertEqual(plan.warnings, [])
        self.assertRegex(plan.describe(), r"hold about \d+ days at one round every 60 min")
        # ...unless --log-mib is given: the index then gets what fits, with a warning.
        plan = prep.plan_card(10 ** 9, SD_CARD, round_minutes=60, log_mib=256)
        self.assertEqual(plan.parts[1].size, 256 * MIB)
        self.assertLess(plan.text_kinds[2].slots, idx.slots)
        self.assertTrue(any("--log-mib 256 holds" in w and "cannot be found" in w
                            for w in plan.warnings), plan.warnings)
        with self.assertRaisesRegex(prep.PrepError, "image index slots"):
            prep.plan_card(10 ** 9, SD_CARD, log_mib=168)
        with self.assertRaisesRegex(prep.PrepError, "--min-round-minutes"):
            prep.plan_card(10 ** 9, SD_CARD, min_round_minutes=10)
        with self.assertRaisesRegex(prep.PrepError, "bad --text"):
            prep.parse_text_kind("data=auto")

    def test_auto_index_card_extracts(self):
        # A card with more than 100 index slots: the 3-digit slot names verify and extract.
        path, plan = build(self.tmp, "auto.img", 10 ** 9, round_minutes=60)
        self.assertEqual(read_card.verify_path(path, quiet=True), [])
        card = read_card.Card(path)
        try:
            k = card.kind(2, "images")
            self.assertEqual(k.slots, plan.text_kinds[2].slots)
            self.assertEqual(len(card.slot_entries(2, k)), k.slots)
            self.assertIsNotNone(card.vols[2].lookup("/log/images/slot_100.txt"))
        finally:
            card.close()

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

        t = prep.DeviceTarget(dev, quiet=True, allow_file=True)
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

        t = prep.DeviceTarget(dev, quiet=True, allow_file=True)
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

    def test_from_old_card_model_in_certs_left_out(self):
        # A model below config/certs/ is not seeded (the firmware would skip it) and not taken
        # into models/ (models only come from the top of config/): it is reported as left out.
        oc = prep.OldCard("test")
        oc.take("config.ini", b"[Digits]\n")
        oc.take("certs/ca.crt", b"CA")
        oc.take("certs/old.tflite", b"TFL3")
        oc.take("certs/sub/Other.TFL", b"TFL3")
        self.assertEqual(sorted(r for r, _ in oc.seed), ["certs/ca.crt", "config.ini"])
        self.assertEqual(oc.models, {})
        self.assertEqual(oc.skipped, ["config/certs/old.tflite (model outside config/)",
                                      "config/certs/sub/Other.TFL (model outside config/)"])
        # The same through the command line, from an old card's folder.
        root = os.path.join(self.tmp, "oldcerts")
        files = dict(self.OLD_FILES)
        files["config/certs/stray.tflite"] = b"TFL3stray"
        for rel, data in files.items():
            path = os.path.join(root, rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "wb") as f:
                f.write(data)
        out = os.path.join(self.tmp, "oc.img")
        r = self.cli("--size", "1GB", "--from-old-card", root, out)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("config/certs/stray.tflite (model outside config/)", r.stdout)
        self.check_seed(out)       # the seed is exactly WANT_SEED: no certs/stray.tflite
        card = read_card.Card(out)
        try:
            self.assertIsNone(card.vols[1].lookup("/models/stray.tflite"))
        finally:
            card.close()

    def config_folder(self, files):
        cfg = os.path.join(self.tmp, "cfgmodels")
        for rel, data in files.items():
            path = os.path.join(cfg, rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "wb") as f:
                f.write(data)
        return cfg

    def test_config_dir_model_in_subfolder_warns(self):
        cfg = self.config_folder({
            "config.ini": b"[Digits]\nModel = /config/top.tflite\n",
            "top.tflite": b"TFL3top", "extra/sub.tflite": b"TFL3sub",
            "extra/deeper/Deep.TFL": b"TFL3deep", "extra/notes.txt": b"n"})
        files, warnings, _ = prep.collect_ro_files(SD_CARD, config_dir=cfg, include_demo=False)
        paths = {p for p, _ in files}
        self.assertIn("models/top.tflite", paths)
        self.assertIn("config_seed/extra/notes.txt", paths)
        self.assertFalse([p for p in paths if p.endswith(("sub.tflite", "Deep.TFL"))], paths)
        self.assertIn("config/extra/sub.tflite left out: models are only taken from the top "
                      "of the config folder", warnings)
        self.assertIn("config/extra/deeper/Deep.TFL left out: models are only taken from the "
                      "top of the config folder", warnings)
        self.assertFalse([w for w in warnings if "top.tflite" in w], warnings)
        # and on the command line
        r = self.cli("--size", "1GB", "--config-dir", cfg, "--plan-only")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("warning: config/extra/sub.tflite left out: models are only taken",
                      r.stderr)

    def test_fw_split_line_like_zerlege_zeile(self):
        # Helper.cpp ZerlegeZeile() with " =, \t": runs of delimiters split, ends trimmed.
        self.assertEqual(prep.fw_split_line("Model = /config/a.tflite"),
                         ["Model", "/config/a.tflite"])
        self.assertEqual(prep.fw_split_line("Model\t/config/a.tflite  ;note"),
                         ["Model", "/config/a.tflite", ";note"])
        self.assertEqual(prep.fw_split_line("Model==,a.tflite,b"), ["Model", "a.tflite", "b"])
        self.assertEqual(prep.fw_split_line("Model ="), ["Model"])
        # findDelimiterPos(): the last delimiter of " =, \t" that occurs at all wins, so a
        # tab beats every blank before it and a blank beats '=' and ','.
        self.assertEqual(prep.fw_split_line("Model = a.tflite\t;note"),
                         ["Model = a.tflite", ";note"])
        self.assertEqual(prep.fw_split_line("Model=/config/a,b c.tflite"),
                         ["Model=/config/a,b", "c.tflite"])
        self.assertEqual(prep.fw_split_line("Model=a.tflite,b"), ["Model=a.tflite", "b"])
        # "password" / "Token" lines split at the first '=' only.
        self.assertEqual(prep.fw_split_line("Model = /config/myToken a.tflite"),
                         ["Model", "/config/myToken a.tflite"])
        self.assertEqual(prep.fw_split_line("Model /config/password.tflite"),
                         ["Model /config/password.tflite"] * 2)

    def test_config_flow_models_like_firmware(self):
        # ClassFlowControll InitFlow() + ClassFlowCNNGeneral::ReadParameter(): only [Analog]
        # and [Digits] (any case) are read, ';[...]' sections are not, getNextLine() skips
        # ';' / '#' comments, ZerlegeZeile() splits, the last Model of a section counts.
        ini = (b"Model = /config/before_any_section.tflite\n"
               b"[Digits]\n"
               b"Model = /config/overridden.tflite\n"
               b"  \tmodel\t=\t/config/sub/b.tfl  ;note\r\n"
               b";Model = /config/comment.tflite\n"
               b"  ; Model = /config/indented_comment.tflite\n"
               b"# Model = /config/hash.tflite\n"
               b"ModelType = /config/type.tflite\n"
               b"Models = /config/plural.tflite\n"
               b"Model\n"
               b"CNNGoodThreshold = 0.5\n"
               b"  [analog]  \r\n"
               b"Model /config/noequals.tflite\n"
               b";[Digits]\n"
               b"Model = /config/disabled_section.tflite\n"
               b"[Digit]\n"
               b"Model = /config/digit_section.tflite\n"
               b"[MQTT]\n"
               b"Model = /config/mqtt.tflite\n"
               b"[DIGITS]\n"
               b"MODEL=/sdcard/config/c.tflite\n"
               b"[Digits] ;second\n"
               b"Model = /config/odd_header.tflite\n"
               b"[Analog]\n"
               b"Model = /config/tab_after.tflite\t;note\n"
               b"[Analog]\n"
               b"Model = d.tflite")
        self.assertEqual(prep.config_flow_models(ini), [
            ("[Digits]", "/config/sub/b.tfl", "b.tfl"),
            ("[analog]", "/config/noequals.tflite", "noequals.tflite"),
            ("[DIGITS]", "/sdcard/config/c.tflite", "c.tflite"),
            ("[Analog]", None, None),
            ("[Analog]", "d.tflite", "d.tflite")])
        # "[Digits] ;second" makes no section here, but the firmware makes a Digits flow for it
        # (CreateClassFlow() compares 7 characters), ReadParameter() rejects it and InitFlow()
        # loops at boot: fw_looping_headers() finds it so that the card is refused.
        self.assertEqual(prep.fw_looping_headers(ini), ["[Digits] ;second"])
        self.assertEqual(prep.config_flow_models(b""), [])
        self.assertEqual(prep.config_flow_models(b"[Digits]\nModel = /config/\n"),
                         [("[Digits]", "/config/", "")])

    def test_fw_looping_headers(self):
        ini = (b"[Digits]\n [digits] \r\n[DIGITS]\n;[DigitsOld]\n#[Digits]x\n[Digit]\n"
               b"Model = [DigitsX]\n;[Digits] ;off\n"
               b"[DigitsOld]\n  [digits]x\t\r\n[Digits]\t;note\n[Digits\n[MQTT]\n"
               b"  [DIGITS_2]")
        self.assertEqual(prep.fw_looping_headers(ini), [
            "[DigitsOld]", "[digits]x", "[Digits]\t;note", "[Digits", "[DIGITS_2]"])
        self.assertEqual(prep.fw_looping_headers(b""), [])
        self.assertIsNone(prep.looping_headers_error(b"[Digits]\n[Analog]\n"))
        self.assertEqual(prep.looping_headers_error(b"[DigitsOld]\n"),
                         "config.ini line '[DigitsOld]': the firmware makes a Digits flow for "
                         "it, rejects the header and loops at boot; rename it to [Digits] (or "
                         ";[Digits] to turn the section off)")

    def test_fw_looping_headers_every_section(self):
        # The correct spellings, and every case of the sections both sides read in any case:
        # no refusal. ";[...]" headers never make a flow, in any case.
        good = (b"[TakeImage]\n[Alignment]\n[Digits]\n[Analog]\n[PostProcessing]\n"
                b"[MQTT]\n[InfluxDB]\n[InfluxDBv2]\n[Webhook]\n[AutoTimer]\n[DataLogging]\n"
                b"[Debug]\n[System]\n[Syslog]\n"
                b" [TakeImage] \r\n\t[Alignment]\t\n[PostProcessing]\r\n"
                b"[analog]\n[ANALOG]\n[digits]\n[DIGITS]\n[mqtt]\n[Mqtt]\n[influxdb]\n"
                b"[INFLUXDB]\n[influxDBV2]\n[INFLUXDBV2]\n[webhook]\n[WEBHOOK]\n"
                b"[autotimer]\n[AUTOTIMER]\n[datalogging]\n[DATALOGGING]\n[debug]\n"
                b"[DEBUG]\n[system]\n[SYSTEM]\n[syslog]\n[SYSLOG]\n"
                b";[takeimage]\n;[ALIGNMENT]\n;[postprocessing]\n;[DigitsOld]\n"
                b"[TakeImage] ;note\n[takeimage]x\n[Alignment2]\n[PostProcessingOld]\n"
                b"[GPIO]\n[gpio]\n[Digit]\n[Unknown]\n")
        self.assertEqual(prep.fw_looping_headers(good), [])
        self.assertIsNone(prep.looping_headers_error(good))
        # Each looping case: [TakeImage], [Alignment] and [PostProcessing] in any other case
        # (CreateClassFlow() upper-cases, their ReadParameter() compares exactly), and any
        # "[DIGITS"-prefixed header other than [Digits] in any case.
        bad = (b"[takeimage]\n[TAKEIMAGE]\n  [Takeimage]\t\r\n[alignment]\n[ALIGNMENT]\n"
               b"[AlignMent]\n[postprocessing]\n[POSTPROCESSING]\n[Postprocessing]\n"
               b"[DigitsOld]\n[digits] ;x\n")
        self.assertEqual(prep.fw_looping_headers(bad), [
            "[takeimage]", "[TAKEIMAGE]", "[Takeimage]", "[alignment]", "[ALIGNMENT]",
            "[AlignMent]", "[postprocessing]", "[POSTPROCESSING]", "[Postprocessing]",
            "[DigitsOld]", "[digits] ;x"])
        tail = " rejects the header and loops at boot; rename it to %s (or ;%s to turn the "
        for header, name, spelling in (("[takeimage]", "TakeImage", "[TakeImage]"),
                                       ("[ALIGNMENT]", "Alignment", "[Alignment]"),
                                       ("[Postprocessing]", "PostProcessing",
                                        "[PostProcessing]"),
                                       ("[DIGITS_2]", "Digits", "[Digits]")):
            self.assertEqual(
                prep.looping_headers_error(header.encode() + b"\n"),
                ("config.ini line '%s': the firmware makes a %s flow for it," % (header, name))
                + (tail % (spelling, spelling)) + "section off)")
        # Several in one file: one message each, in file order, joined.
        err = prep.looping_headers_error(b"[TakeImage]\n[takeImage]\n[Digits]\n"
                                         b"[POSTPROCESSING]\n")
        self.assertEqual(err.count("config.ini line"), 2)
        self.assertLess(err.index("'[takeImage]'"), err.index("'[POSTPROCESSING]'"))
        self.assertIn("rename it to [TakeImage]", err)
        self.assertIn("rename it to [PostProcessing]", err)
        # The table covers every section CreateClassFlow() makes a flow for, once each.
        self.assertEqual(sorted(e[5] for e in prep.FW_FLOW_HEADERS), sorted([
            "[TakeImage]", "[Alignment]", "[Analog]", "[Digits]", "[MQTT]", "[InfluxDB]",
            "[InfluxDBv2]", "[Webhook]", "[PostProcessing]", "[AutoTimer]", "[DataLogging]",
            "[Debug]", "[System]", "[Syslog]"]))

    def test_fw_config_lines_like_fgets(self):
        # InitFlow() / getNextLine(): fgets(zw, 1024) reads at most 1023 bytes, newline
        # included, and std::string(zw) ends each piece at its first NUL.
        self.assertEqual(prep.fw_config_lines(b""), [])
        self.assertEqual(prep.fw_config_lines(b"a\n\nb"), ["a\n", "\n", "b"])
        self.assertEqual(prep.fw_config_lines(b"x" * 1023 + b"\n"), ["x" * 1023, "\n"])
        self.assertEqual(prep.fw_config_lines(b"y" * 2500 + b"\nz\n"),
                         ["y" * 1023, "y" * 1023, "y" * 454 + "\n", "z\n"])
        self.assertEqual(prep.fw_config_lines(b"\x00a\nb\x00\x00c\n\xe9\n"),
                         ["", "b", "\xe9\n"])
        # The firmware sees "[takeimage]", makes a TakeImage flow, rejects it and loops.
        nul = b"[takeimage]\x00x\n"
        self.assertEqual(prep.fw_looping_headers(nul), ["[takeimage]"])
        self.assertIn("config.ini line '[takeimage]'", prep.looping_headers_error(nul))
        # A comment line of 1023 bytes or more: the firmware reads its first 1023 bytes as one
        # line and what follows as the next, here a header that loops.
        long_ini = b"[TakeImage]\n;" + b"x" * 1022 + b"[takeimage]\n[Alignment]\n"
        self.assertEqual(prep.fw_config_lines(long_ini),
                         ["[TakeImage]\n", ";" + "x" * 1022, "[takeimage]\n", "[Alignment]\n"])
        self.assertEqual(prep.fw_looping_headers(long_ini), ["[takeimage]"])
        self.assertIsNotNone(prep.looping_headers_error(long_ini))
        # One byte shorter, the '[' falls in the first piece: no header.
        short_ini = b";" + b"x" * 1021 + b"[takeimage]\n"
        self.assertEqual(prep.fw_looping_headers(short_ini), [])
        # The Model reading sees the same pieces.
        self.assertEqual(
            prep.config_flow_models(b";" + b"x" * 1022 + b"[Analog]\nModel = a.tflite\n"
                                    b"[Digits]\nModel = b.tflite\x00junk\n"),
            [("[Analog]", "a.tflite", "a.tflite"), ("[Digits]", "b.tflite", "b.tflite")])
        self.assertEqual(
            prep.config_flow_models(b"[Analog]\nModel = " + b"m" * 1015 + b"Model = c.tfl\n"),
            [("[Analog]", "c.tfl", "c.tfl")])

    def test_fw_flow_headers_disjoint(self):
        # _fw_looping_section() stops at the first entry that matches, CreateClassFlow() lets
        # the last one win: no line may match two entries. Each key (and, for the "[DIGITS"
        # prefix, lines that start with it) matches its own entry only.
        for entry in prep.FW_FLOW_HEADERS:
            key, prefix = entry[0], entry[1]
            lines = [key] + ([key + "]", key + "OLD", key + "] ;X"] if prefix else [])
            for line in lines:
                self.assertEqual(
                    [e[0] for e in prep.FW_FLOW_HEADERS if prep.fw_creates_flow(e, line)],
                    [key], line)
        # Every spelling a ReadParameter() accepts, and every correct spelling, makes at most
        # one flow.
        for entry in prep.FW_FLOW_HEADERS:
            for text in entry[2] + (entry[5],):
                up = prep._fw_upper(text)
                self.assertLessEqual(
                    sum(1 for e in prep.FW_FLOW_HEADERS if prep.fw_creates_flow(e, up)), 1,
                    text)

    def test_stock_configs_never_loop(self):
        for rel in ("config/config.ini", "demo/config.ini"):
            with open(os.path.join(SD_CARD, rel), "rb") as f:
                ini = f.read()
            self.assertEqual(prep.fw_looping_headers(ini), [], rel)
            self.assertIsNone(prep.looping_headers_error(ini), rel)
        plan = prep.plan_card(10 ** 9, SD_CARD, include_demo=True)
        self.assertIsNone(plan.config_error)

    def test_config_looping_header_refuses_the_card(self):
        cfg = self.config_folder({
            "config.ini": (b"[Digits]\nModel = /config/here.tflite\n"
                           b"[Digits] ;old meter\nModel = /config/here.tflite\n"),
            "here.tflite": b"TFL3here"})
        msg = ("config.ini line '[Digits] ;old meter': the firmware makes a Digits flow for "
               "it, rejects the header and loops at boot; rename it to [Digits]")
        for kw in ({}, {"allow_oversize_seed": True}):
            plan = prep.plan_card(10 ** 9, SD_CARD, config_dir=cfg, include_demo=False, **kw)
            self.assertIn(msg, plan.config_error)
            self.assertIsNone(plan.seed_error)
            with self.assertRaises(prep.PrepError) as cm:
                plan.check_writable()
            self.assertIn(msg, str(cm.exception))
            with self.assertRaises(prep.PrepError):
                prep.write_card(plan, None)     # refused before the target is touched
        # Without a seed nothing of config.ini is written, so nothing to refuse.
        plan = prep.plan_card(10 ** 9, SD_CARD, config_dir=cfg, include_demo=False,
                              include_seed=False)
        self.assertIsNone(plan.refusal())
        # An old card's config.ini is checked the same way.
        oc = prep.OldCard("test")
        oc.take("config.ini", b"[DigitsOld]\nModel = /config/kept.tflite\n")
        oc.take("kept.tflite", b"TFL3")
        plan = prep.plan_card(10 ** 9, SD_CARD, old_card=oc.finish(), include_demo=False)
        self.assertIn("config.ini line '[DigitsOld]'", plan.refusal())
        # Every config.ini-named file is checked; a later clean one clears no earlier error.
        err = prep.seed_config_error([("CONFIG.INI", b"[takeimage]\n"),
                                      ("config.ini", b"[Digits]\n"),
                                      ("sub/config.ini", b"[DigitsOld]\n"),
                                      ("Config.ini", b"[POSTPROCESSING]\n"),
                                      ("config.ini", b"[TakeImage]\n")])
        self.assertIn("'[takeimage]'", err)
        self.assertIn("'[POSTPROCESSING]'", err)
        self.assertNotIn("DigitsOld", err)      # not at the top of the seed
        self.assertLess(err.index("'[takeimage]'"), err.index("'[POSTPROCESSING]'"))
        self.assertIsNone(prep.seed_config_error([("config.ini", b"[Digits]\n"),
                                                  ("ref0.jpg", b"[takeimage]\n")]))
        self.assertIsNone(prep.seed_config_error([]))

        # --plan-only: the plan is shown, then the error; no override flag helps.
        for extra in ([], ["--allow-oversize-seed"]):
            r = self.cli("--size", "1GB", "--plan-only", "--no-demo", "--config-dir", cfg,
                         *extra)
            self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
            self.assertIn("Settings seed (partition 1", r.stdout)
            self.assertIn("error: " + msg, r.stderr)
            self.assertIn("; the card would be refused", r.stderr)
            self.assertNotIn("nothing was written", r.stderr)
        # An image file: refused, no file made.
        img = os.path.join(self.tmp, "looping.img")
        r = self.cli("--size", "1GB", "-q", "--no-demo", "--config-dir", cfg, img)
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("error: " + msg, r.stderr)
        self.assertIn("; nothing was written", r.stderr)
        self.assertFalse(os.path.exists(img))
        # A device (a file standing in for one): refused before the erase confirmation, with
        # every confirmation flag given; not a byte changed.
        dev = os.path.join(self.tmp, "fake_card")
        with open(dev, "wb") as f:
            f.write(b"\xa5" * MIB)
            f.truncate(10 ** 9)
        r = self.cli("--device", dev, "--force", "--yes-really-erase", "--no-demo",
                     "--expect-size", str(10 ** 9), "--config-dir", cfg)
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("Settings seed (partition 1", r.stdout)
        self.assertIn("error: " + msg, r.stderr)
        self.assertIn("; nothing was written", r.stderr)
        self.assertNotIn("About to ERASE", r.stdout + r.stderr)
        with open(dev, "rb") as f:
            self.assertEqual(f.read(MIB), b"\xa5" * MIB)
            f.seek(0, 2)
            self.assertEqual(f.tell(), 10 ** 9)

    def test_config_model_line_without_model_warns(self):
        cfg = self.config_folder({
            "config.ini": (b"[Digits]\nModel = /config/Here.tflite\n"
                           b"[Analog]\nModel = /config/missing.tflite\n"
                           b";Model = /config/disabled.tflite\n"
                           b";[Analog]\nModel = /config/disabled_section.tflite\n"
                           b"[MQTT]\nModel = /config/not_flow.tflite\n"
                           b"[Digits]\nModel = /config/sub/here.tflite ;inline\n"
                           b"[Digits]\nModel /other/HERE.TFLITE\n"
                           b"[Digits]\nModel = /sdcard/config/gone.tflite\n"
                           b"[Analog]\nCNNGoodThreshold = 0.5\n"),
            "here.TFLITE": b"TFL3here", "sub/nested.tflite": b"TFL3n"})
        files, warnings, _ = prep.collect_ro_files(SD_CARD, config_dir=cfg, include_demo=False)
        missing = [w for w in warnings if "no model for it" in w]
        self.assertEqual(missing, [
            "config.ini [Analog] Model /config/missing.tflite: missing.tflite is not in "
            "models/, so the firmware would find no model for it",
            "config.ini [Digits] Model /sdcard/config/gone.tflite: gone.tflite is not in "
            "models/, so the firmware would find no model for it",
            "config.ini [Analog] has no Model line the firmware reads, so it would find no "
            "model for it"])
        # The same check for an old card's config.ini, against the old card's models.
        oc = prep.OldCard("test")
        oc.take("config.ini", b"[Digits]\nModel = /config/gone.tflite\n"
                              b"[Analog]\nModel = /config/kept.tflite\n")
        oc.take("kept.tflite", b"TFL3")
        files, warnings, _ = prep.collect_ro_files(SD_CARD, include_demo=False,
                                                   old_card=oc.finish())
        self.assertEqual([w for w in warnings if "no model for it" in w], [
            "config.ini [Digits] Model /config/gone.tflite: gone.tflite is not in models/, so "
            "the firmware would find no model for it"])
        # No seed, no check; the stock sd-card/config is complete.
        _, warnings, _ = prep.collect_ro_files(SD_CARD, config_dir=cfg, include_demo=False,
                                               include_seed=False)
        self.assertFalse([w for w in warnings if "no model for it" in w], warnings)
        _, warnings, _ = prep.collect_ro_files(SD_CARD, include_demo=False)
        self.assertFalse([w for w in warnings if "no model for it" in w], warnings)
        r = self.cli("--size", "1GB", "--config-dir", cfg, "--plan-only")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("warning: config.ini [Analog] Model /config/missing.tflite: "
                      "missing.tflite is not in models/", r.stderr)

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

    def test_wlan_never_on_partition_1(self):
        # Copies of wlan.ini anywhere in an old card's config/ (certs/ included), in a config
        # folder or among the web pages stay off the read-only partition 1: the firmware could
        # never delete them there. Only the old card's top-level wlan.ini (the one the old
        # firmware used) goes to partition 2, where the firmware imports it into flash and
        # deletes it.
        root = os.path.join(self.tmp, "oldwlan")
        files = dict(self.OLD_FILES)
        files.update({"config/certs/wlan.ini": b"WLAN-SECRET-1",
                      "config/WLAN.INI": b"WLAN-SECRET-2",
                      "config/wlanin~1.bak": b"WLAN-SECRET-3",
                      "config/ wlan.ini.old": b"WLAN-SECRET-4"})
        for rel, data in files.items():
            p = os.path.join(root, rel)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "wb") as f:
                f.write(data)
        html = os.path.join(self.tmp, "html")
        os.makedirs(os.path.join(html, "sub"))
        for n in ("index.html", "sub/Wlan.ini.bak"):
            with open(os.path.join(html, n), "wb") as f:
                f.write(b"WLAN-SECRET-5" if "lan" in n else b"<html>")
        out = os.path.join(self.tmp, "wl.img")
        r = self.cli("--size", "1GB", "--from-old-card", root, "--html-dir", html, out)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("config/certs/wlan.ini (WiFi settings", r.stdout)
        self.assertIn("html/sub/Wlan.ini.bak left out", r.stderr)
        card = read_card.Card(out)
        try:
            v1 = card.vols[1]
            for path, e in v1.walk():
                if not e.is_dir:
                    self.assertFalse(b"WLAN-SECRET" in v1.read_file(e), path)
                    self.assertFalse(prep.is_wlan_file(path), path)
            self.assertEqual(card.vols[2].read_path("/wlan.ini"), self.OLD_FILES["wlan.ini"])
            self.assertEqual(v1.read_path("/html/index.html"), b"<html>")
        finally:
            card.close()

    def test_wlan_secret_names(self):
        # wlan_secret_path.cpp isWlanSecretFile(): every path component, any case, copies,
        # short names (hashed ones too: FatFs keeps "WLA", Windows "WL": any "WL...~...").
        # test_firmware.py checks the firmware's own cases and, with a compiler, the C++ code.
        for path in ("wlan.ini", "WLAN.INI", "config/Wlan.Ini.bak", "a/wlan.ini/b",
                     " wlan.ini", "WLANIN~1.TMP", "x\\wlan.ini", "wlan.ini.",
                     "certs/wla~2", "x/wl~1", "WL1A2B~1.TMP"):
            self.assertTrue(prep.is_wlan_file(path), path)
        for path in ("wlan.in", "mywlan.ini", "config/config.ini", "wla.ini", "x/w~1",
                     "wlan_ini", ""):
            self.assertFalse(prep.is_wlan_file(path), path)

    def test_pwrite_all(self):
        path = os.path.join(self.tmp, "pw")
        with open(path, "wb") as f:
            f.truncate(64)
        fd = os.open(path, os.O_RDWR)
        real = os.pwrite
        calls = []

        def short(fd_, data, off):
            calls.append(len(data))
            return real(fd_, bytes(data[:3]), off)      # at most 3 bytes per call
        try:
            prep.os.pwrite = short
            prep.pwrite_all(fd, b"0123456789", 5)
            self.assertEqual(calls, [10, 7, 4, 1])
            prep.os.pwrite = lambda fd_, data, off: 0
            with self.assertRaisesRegex(OSError, "made no progress"):
                prep.pwrite_all(fd, b"x", 0)
        finally:
            prep.os.pwrite = real
            os.close(fd)
        with open(path, "rb") as f:
            self.assertEqual(f.read()[:16], bytes(5) + b"0123456789" + bytes(1))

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
