"""The tools against the firmware's own storage code.

Run: cd tools/sdcard && python3 -m unittest

* ManifestGrammar: cardfmt's (and so read_card's and prepare_sdcard's) manifest parser against a
  table of cases whose results were taken from the firmware's parse_manifest() (manifest.cpp).
  Always runs; FirmwareHarness checks the same table against the C++ code when it can.
* FirmwareHarness: builds hosttest/fw_harness.cpp with the firmware's jomjol_storage writers
  (prealloc_text.cpp, prealloc_image.cpp, manifest.cpp) and ESP-IDF's FatFS, lets them write
  days of logs and images (with reboots and power cuts, rings wrapping) onto a card image made by
  prepare_sdcard.py, and checks that read_card.py extracts exactly what the firmware itself reads
  back (read_day_chunk() for every text day, read() for the newest image of every slot),
  including with holes punched into the text. Skipped (with the reason) without g++/gcc or the
  ESP-IDF FatFS sources (see test_cards.py: FATFS_SRC, IDF_PATH, ...).
"""

import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import cardfmt  # noqa: E402
import prepare_sdcard as prep  # noqa: E402
import read_card  # noqa: E402
import test_cards as tc  # noqa: E402
from fatfs import MIB, SECTOR  # noqa: E402

STORAGE_SRC = os.path.join(tc.REPO, "code", "components", "jomjol_storage")

X65 = "x" * 65
X33 = "x" * 33
# (name, manifest text, firmware result): "OK [kind|dir|slots|bytes|ext]..." or "ERR line N: why"
MANIFEST_CASES = [
    ("tool default", "kind=message dir=log/message slots=32 bytes=4194304 ext=txt\n",
     "OK [message|log/message|32|4194304|txt]"),
    ("crlf", "kind=roi dir=roi slots=10 bytes=16384 ext=jpg\r\n", "OK [roi|roi|10|16384|jpg]"),
    ("no ext", "kind=roi dir=roi slots=10 bytes=16384\n", "OK [roi|roi|10|16384|]"),
    ("comment line", "# made by hand\nkind=roi dir=roi slots=10 bytes=16384 ext=jpg\n",
     "OK [roi|roi|10|16384|jpg]"),
    ("trailing comment", "kind=roi dir=roi slots=10 bytes=16384 ext=jpg # x\n",
     "OK [roi|roi|10|16384|jpg]"),
    ("tab sep", "kind=roi\tdir=roi slots=10 bytes=16384 ext=jpg\n", "OK [roi|roi|10|16384|jpg]"),
    ("two spaces", "kind=roi  dir=roi slots=10 bytes=16384 ext=jpg\n",
     "OK [roi|roi|10|16384|jpg]"),
    ("key order", "dir=roi kind=roi slots=10 bytes=16384 ext=jpg\n", "OK [roi|roi|10|16384|jpg]"),
    ("unknown key", "kind=roi dir=roi slots=10 bytes=16384 ext=jpg ver=2\n",
     "OK [roi|roi|10|16384|jpg]"),
    ("upper kind", "kind=Roi dir=roi slots=10 bytes=16384 ext=jpg\n", "OK [Roi|roi|10|16384|jpg]"),
    ("dash kind", "kind=my-roi dir=roi slots=10 bytes=16384 ext=jpg\n",
     "OK [my-roi|roi|10|16384|jpg]"),
    ("digit kind", "kind=1roi dir=roi slots=10 bytes=16384 ext=jpg\n",
     "OK [1roi|roi|10|16384|jpg]"),
    ("leading slash dir", "kind=roi dir=/roi slots=10 bytes=16384 ext=jpg\n",
     "ERR line 1: bad dir"),
    ("dotdot dir", "kind=roi dir=../x slots=10 bytes=16384 ext=jpg\n", "ERR line 1: bad dir"),
    ("dup kind", "kind=roi dir=roi slots=10 bytes=16384 ext=jpg\n"
     "kind=roi dir=r2 slots=10 bytes=16384 ext=jpg\n", "ERR line 2: duplicate kind name"),
    ("jpg 512B", "kind=roi dir=roi slots=10 bytes=512 ext=jpg\n",
     "ERR line 1: bad image slot size"),
    ("jpg 16MiB", "kind=raw dir=raw slots=10 bytes=16777216 ext=jpg\n",
     "ERR line 1: bad image slot size"),
    ("txt 401 slots", "kind=m dir=log/m slots=401 bytes=4096 ext=txt\n",
     "ERR line 1: too many text slots"),
    ("txt 101 slots", "kind=m dir=log/m slots=101 bytes=4096 ext=txt\n",
     "OK [m|log/m|101|4096|txt]"),
    ("txt 512MiB", "kind=m dir=log/m slots=2 bytes=536870912 ext=txt\n",
     "ERR line 1: bad text slot size"),
    ("bytes not /512", "kind=roi dir=roi slots=10 bytes=16000 ext=jpg\n", "ERR line 1: bad bytes"),
    ("leading space", " kind=roi dir=roi slots=10 bytes=16384 ext=jpg\n",
     "OK [roi|roi|10|16384|jpg]"),
    ("no newline", "kind=roi dir=roi slots=10 bytes=16384 ext=jpg", "OK [roi|roi|10|16384|jpg]"),
    ("empty ext", "kind=a dir=a slots=1 bytes=4096 ext=", "ERR line 1: bad ext"),
    ("empty key", "kind=a dir=a slots=1 bytes=4096 =x", "ERR line 1: token is not key=value"),
    ("bare word", "kind=a dir=a slots=1 bytes=4096 x", "ERR line 1: token is not key=value"),
    ("empty kind", "kind= dir=a slots=1 bytes=4096", "ERR line 1: bad kind"),
    ("zero slots", "kind=a dir=a slots=0 bytes=4096", "ERR line 1: bad slots"),
    ("leading zeros", "kind=a dir=a slots=00010 bytes=4096", "OK [a|a|10|4096|]"),
    ("11 digits", "kind=a dir=a slots=12345678901 bytes=4096", "ERR line 1: bad slots"),
    ("plus sign", "kind=a dir=a slots=+1 bytes=4096", "ERR line 1: bad slots"),
    ("bytes 2^32", "kind=a dir=a slots=1 bytes=4294967296", "ERR line 1: bad bytes"),
    ("dot part", "kind=a dir=a/./b slots=1 bytes=4096", "ERR line 1: bad dir"),
    ("trailing slash", "kind=a dir=a/ slots=1 bytes=4096", "ERR line 1: bad dir"),
    ("dir chars", "kind=a dir=a.b/c-d_e slots=1 bytes=4096", "OK [a|a.b/c-d_e|1|4096|]"),
    ("dir 65", "kind=a dir=%s slots=1 bytes=4096" % X65, "ERR line 1: bad dir"),
    ("kind 33", "kind=%s dir=a slots=1 bytes=4096" % X33, "ERR line 1: bad kind"),
    ("dup key", "kind=a kind=b dir=a slots=1 bytes=4096", "ERR line 1: duplicate kind"),
    ("missing bytes", "kind=a dir=a slots=1", "ERR line 1: missing kind, dir, slots or bytes"),
    ("no ext 256MiB+", "kind=a dir=a slots=1 bytes=268435968", "ERR line 1: slot too big"),
    ("no ext 256MiB", "kind=a dir=a slots=1 bytes=268435456", "OK [a|a|1|268435456|]"),
    ("upper ext", "kind=a dir=a slots=1 bytes=4096 ext=TXT", "ERR line 1: bad ext"),
    ("# inside a token", "kind=a dir=a slots=1 bytes=4096 ext=jpg#c", "ERR line 1: bad ext"),
    ("# in kind", "kind=a#b dir=a slots=1 bytes=4096", "ERR line 1: bad kind"),
    ("txt 2 KiB", "kind=a dir=a slots=1 bytes=2048 ext=txt", "ERR line 1: bad text slot size"),
    ("txt 400 slots", "kind=a dir=a slots=400 bytes=4096 ext=txt", "OK [a|a|400|4096|txt]"),
    ("jpg 1000001 slots", "kind=a dir=a slots=1000001 bytes=4096 ext=jpg", "ERR line 1: bad slots"),
    ("jpg 1 KiB", "kind=a dir=a slots=1000000 bytes=1024 ext=jpg",
     "OK [a|a|1000000|1024|jpg]"),
    ("jpg 8MiB+", "kind=a dir=a slots=1 bytes=8389120 ext=jpg", "ERR line 1: bad image slot size"),
    ("non-ASCII kind", "kind=\u00e9 dir=a slots=1 bytes=4096", "ERR line 1: bad kind"),
    ("non-ASCII unknown", "kind=a dir=a slots=1 bytes=4096 note=\u00e9", "OK [a|a|1|4096|]"),
    ("CR inside a line", "kind=a dir=a slots=1 bytes=4096\rkind=b", "ERR line 1: bad bytes"),
    ("NUL byte", "kind=a dir=a slots=1 bytes=4096\0", "ERR line 0: NUL byte"),
]


def cardfmt_result(text):
    try:
        entries = cardfmt.parse_manifest(text)
    except cardfmt.ManifestError as e:
        return "ERR " + str(e)
    return "OK" + "".join(" [%s|%s|%d|%d|%s]" % (e.kind, e.dir, e.slots, e.slot_bytes, e.ext)
                          for e in entries)


class ManifestGrammar(unittest.TestCase):
    def test_table(self):
        for name, text, want in MANIFEST_CASES:
            with self.subTest(name):
                self.assertEqual(cardfmt_result(text), want)

    def test_read_card_uses_it(self):
        for name, text, want in MANIFEST_CASES:
            with self.subTest(name):
                try:
                    ks = read_card.parse_manifest(text, "jpg")
                    got = "OK" + "".join(" [%s|%s]" % (k.name, k.ext) for k in ks)
                except read_card.FatError as e:
                    got = "ERR " + str(e)
                self.assertEqual(got.split()[0], want.split()[0])
                if want.startswith("ERR"):
                    self.assertIn(want[4:], got)
                elif "|]" in want:
                    self.assertIn("|jpg]", got)      # no ext: the partition's default

    def test_file_limits(self):
        line = "kind=k%d dir=d%d slots=1 bytes=4096\n"
        nine = "".join(line % (i, i) for i in range(9))
        with self.assertRaisesRegex(cardfmt.ManifestError, "too many kinds"):
            cardfmt.parse_manifest_file(nine.encode())
        self.assertEqual(len(cardfmt.parse_manifest_file(nine[:nine.rindex("kind=k8")]
                                                         .encode())), 8)
        big = ("# " + "x" * 4094 + "\n").encode()
        self.assertEqual(len(big), 4097)
        with self.assertRaisesRegex(cardfmt.ManifestError, "too big"):
            cardfmt.parse_manifest_file(big)
        self.assertEqual(cardfmt.parse_manifest_file(b"#" + big[2:]), [])

    def test_prepare_checks_its_manifests(self):
        k = prep.TextKind("message", 2, 4096)
        prep.check_manifest(k.manifest_line().encode(), [k], "txt", "x")
        with self.assertRaisesRegex(prep.PrepError,
                                    "rejected by the firmware: line 1: too many text slots"):
            prep.check_manifest(b"kind=message dir=log/message slots=500 bytes=4096 ext=txt\n",
                                [k], "txt", "x")


# ---------------------------------------------------------------------------------------------

def harness_skip_reason():
    reason = tc.host_fatfs_skip_reason()
    if reason:
        return reason
    if not shutil.which("g++"):
        return "no C++ compiler (g++) on PATH"
    if not os.path.isfile(os.path.join(STORAGE_SRC, "prealloc_text.cpp")):
        return "firmware sources not found at %s" % STORAGE_SRC
    return None


_HARNESS = None


def harness():
    global _HARNESS
    if _HARNESS is None:
        src = tc.fatfs_src()
        d = tempfile.mkdtemp(prefix="fw_harness_")
        import atexit
        atexit.register(shutil.rmtree, d, True)
        for n in ("ff.c", "ff.h", "ffunicode.c", "diskio.h"):
            shutil.copy(os.path.join(src, n), d)
        for n in ("ffconf.h", "fw_harness.cpp"):
            shutil.copy(os.path.join(HERE, "hosttest", n), d)
        cc = shutil.which("gcc") or shutil.which("cc")
        steps = [[cc, "-O1", "-c", "ff.c", "ffunicode.c"],
                 ["g++", "-O1", "-std=c++17", "-I.", "-I" + STORAGE_SRC, "-o", "fw_harness",
                  "fw_harness.cpp"] +
                 [os.path.join(STORAGE_SRC, n) for n in
                  ("prealloc_text.cpp", "prealloc_image.cpp", "manifest.cpp")] +
                 ["ff.o", "ffunicode.o"]]
        for cmd in steps:
            r = subprocess.run(cmd, cwd=d, capture_output=True, text=True)
            if r.returncode:
                raise RuntimeError("fw_harness build failed:\n" + r.stderr[-3000:])
        _HARNESS = os.path.join(d, "fw_harness")
    return _HARNESS


def run_harness(*args, stdin=None):
    env = dict(os.environ, TZ="UTC0")
    r = subprocess.run([harness()] + list(args), input=stdin, capture_output=True, env=env)
    return r


@unittest.skipIf(harness_skip_reason(), harness_skip_reason())
class FirmwareHarness(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="aiote_fwh_")
        # Small rings so they wrap: 3 days of 24 rounds = 72 images per kind into 50 / 20
        # slots; 4 index days, 10 message days.
        cls.img, _ = tc.build(cls.tmp, "card.img", 600 * MIB, log_mib=96,
                              text_specs=["message=10x4MiB", "data=10x1MiB", "images=4x1MiB"],
                              image_specs=["roi=16KiBx50", "raw=256KiBx20"], img_free_mib=8)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_manifest_table_matches_firmware(self):
        for name, text, want in MANIFEST_CASES:
            with self.subTest(name):
                r = run_harness("parse", stdin=text.encode("utf-8"))
                self.assertEqual(r.stdout.decode().strip(), want)

    def simulate(self, name, mode, days=3, per_day=24, seed=5):
        work = os.path.join(self.tmp, name)
        os.makedirs(work)
        card = os.path.join(work, "card.img")
        subprocess.run(["cp", "--sparse=always", self.img, card], check=True)
        r = run_harness(card, mode, work, str(days), str(per_day), str(seed))
        log = r.stdout.decode()
        self.assertEqual(r.returncode, 0, log + r.stderr.decode()[-2000:])
        self.assertIn("writes outside resolved extents: 0", log)
        return work, card

    def fw_view(self, card, work, name="fwdump"):
        out = os.path.join(work, name)
        shutil.rmtree(out, ignore_errors=True)
        os.makedirs(out)
        r = run_harness(card, "fwdump", out)
        self.assertEqual(r.returncode, 0, r.stdout.decode() + r.stderr.decode()[-2000:])
        text = {}
        for kind in os.listdir(out):
            if os.path.isdir(os.path.join(out, kind)):
                for n in os.listdir(os.path.join(out, kind)):
                    with open(os.path.join(out, kind, n), "rb") as f:
                        text[(kind, n)] = f.read()
        images = {}
        with open(os.path.join(out, "images.tsv")) as f:
            for line in f:
                kind, slot, length, t, ok = line.split()
                images[(kind, int(slot))] = (int(length), int(t), ok == "1")
        return text, images

    def extract(self, card, work, name="extract"):
        out = os.path.join(work, name)
        shutil.rmtree(out, ignore_errors=True)
        c = read_card.Card(card)
        try:
            summary = read_card.extract(c, out)
        finally:
            c.close()
        text = {}
        logs = os.path.join(out, "logs")
        for kind in os.listdir(logs):
            for n in os.listdir(os.path.join(logs, kind)):
                with open(os.path.join(logs, kind, n), "rb") as f:
                    text[(kind, n)] = f.read()
        images = {}
        idir = os.path.join(out, "images")
        for kind in os.listdir(idir) if os.path.isdir(idir) else []:
            for n in os.listdir(os.path.join(idir, kind)):
                with open(os.path.join(idir, kind, n), "rb") as f:
                    images[(kind, n)] = f.read()
        return text, images, summary

    def saved_images(self, work):
        """{(kind, slot): (time, length, name, bytes)} of the newest save of every slot."""
        newest = {}
        with open(os.path.join(work, "expect_img.tsv")) as f:
            for line in f:
                t, kind, slot, ln, name, fn, _ = line.rstrip("\n").split("\t")
                with open(fn, "rb") as g:
                    newest[(kind, int(slot))] = (int(t), int(ln), name, g.read())
        return newest

    def compare(self, card, work):
        fw_text, fw_img = self.fw_view(card, work)
        text, images, summary = self.extract(card, work)
        # Text: every day the firmware serves, byte for byte, and nothing else.
        self.assertTrue(fw_text)
        self.assertEqual(sorted(text), sorted(fw_text), summary)
        for key in fw_text:
            self.assertEqual(text[key], fw_text[key], key)
        # Images: exactly the newest index lines the firmware's read() accepts.
        saved = self.saved_images(work)
        want = {}
        for (kind, slot), (length, t, ok) in fw_img.items():
            if not ok:
                continue
            st, sl, name, data = saved[(kind, slot)]
            self.assertEqual((st, sl), (t, length))
            stamp = read_card._utc(t).strftime("%Y%m%dT%H%M%SZ")
            want[(kind, "%s_%s" % (stamp, read_card._safe_name(name)))] = data
        self.assertEqual(sorted(images), sorted(want), summary)
        for key in want:
            self.assertEqual(images[key], want[key], key)
        refused = sum(1 for v in fw_img.values() if not v[2])
        return summary, refused

    def test_modes(self):
        for mode in ("noreboot", "reboot", "crash"):
            with self.subTest(mode):
                work, card = self.simulate("m_" + mode, mode)
                summary, refused = self.compare(card, work)
                self.assertEqual(refused, 0, summary)
                self.assertEqual(read_card.verify_path(card, deep=True, quiet=True), [])

    def test_lost_index_lines_after_power_cut(self):
        # crashend: images saved in the last rounds lose their index lines in the power cut;
        # their slots held older images the index still names. The firmware's read() refuses
        # those, and extract must skip them instead of cutting the new image to the old length.
        work, card = self.simulate("crashend", "crashend")
        summary, refused = self.compare(card, work)
        self.assertGreater(refused, 0, summary)
        self.assertIn("%d image(s) skipped" % refused, summary)
        self.assertIn("rewritten after this index line", summary)
        self.assertEqual(read_card.verify_path(card, deep=True, quiet=True), [])

    def message_slot(self, card, day):
        """(absolute offset, size, path) of the message slot holding a day."""
        c = read_card.Card(card)
        try:
            k = c.kind(2, "message")
            for s, e in c.slot_entries(2, k).items():
                tv = c.read_text_slot(e)
                if tv.text.startswith(b"# aiote slot day=" + day.encode()):
                    off, _, contiguous = c.vols[2].extent(e)
                    self.assertTrue(contiguous)
                    return c.vols[2].offset + off, e.size, k.slot_path(s)
        finally:
            c.close()
        raise AssertionError("no message slot for " + day)

    def test_holes(self):
        work, card = self.simulate("holes", "reboot")
        off, size, path = self.message_slot(card, "2026-12-22")
        # Replace the day with a longer text (the firmware's header, 4000 lines), then punch
        # holes into it the way card faults do.
        header = b"# aiote slot day=2026-12-22 kind=message".ljust(511) + b"\n"
        body = b"".join(b"[%d] line %d %s\n" % (1797897600 + i, i, b"z" * (i % 50))
                        for i in range(4000))
        with open(card, "r+b") as f:
            f.seek(off)
            f.write(bytes(size))
            f.seek(off)
            f.write(header + body)
            f.seek(off + 20 * SECTOR)              # one zeroed sector
            f.write(bytes(SECTOR))
            f.seek(off + 40 * SECTOR)              # ten zeroed sectors
            f.write(bytes(10 * SECTOR))
            f.seek(off + 60 * SECTOR + 100)        # a NUL run inside a sector
            f.write(bytes(40))
        summary, refused = self.compare(card, work)
        self.assertIn("3 hole(s) skipped", summary)
        self.assertEqual(read_card.verify_path(card, deep=True, quiet=True), [])
        r = subprocess.run([sys.executable, os.path.join(HERE, "read_card.py"), "verify",
                            "--deep", card], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertIn("hole(s) of NUL bytes", r.stdout)
        # A zero run longer than the firmware's end search looks past ends the day there: the
        # tool reads the same (compare), and verify --deep reports the text it never reads.
        self.assertGreater(len(header + body), 300 * SECTOR)
        with open(card, "r+b") as f:
            f.seek(off + 200 * SECTOR)             # covers sector 256, where the search probes
            f.write(bytes(70 * SECTOR))
        summary, _ = self.compare(card, work)
        probs = read_card.verify_path(card, deep=True, quiet=True)
        self.assertTrue(any(path in p and "never reads it" in p for p in probs), probs)


if __name__ == "__main__":
    unittest.main()
