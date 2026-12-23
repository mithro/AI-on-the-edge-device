"""config_seed/ against the firmware's settings partition check.

Run: cd tools/sdcard && python3 -m unittest

The firmware (code/components/jomjol_storage/settings_fs.cpp, plan_tree() and
settings_fs_seed_from_card()) copies config_seed/ into its 448 KiB LittleFS settings partition
only when its estimate fits: each file rounded up to 4 KiB blocks plus one block, two blocks per
folder, plus a four block reserve, against the partition's free space. prepare_sdcard.py makes
the same estimate (seed_flash_estimate) and refuses a seed the firmware would not take, unless
--allow-oversize-seed.

* SeedArithmetic: the estimate itself, file by file.
* SeedLimits: plan_card() and the command line under, near and over the limit.
* SeedSources: the tool's constants against settings_fs.cpp and partitions.csv.
"""

import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import prepare_sdcard as prep  # noqa: E402

REPO = os.path.normpath(os.path.join(HERE, "..", ".."))
SD_CARD = os.path.join(REPO, "sd-card")
SETTINGS_FS = os.path.join(REPO, "code", "components", "jomjol_storage", "settings_fs.cpp")
PARTITIONS = os.path.join(REPO, "code", "partitions.csv")

KIB = 1024
BLOCK = 4096
CONFIG_INI = b"[MakeImage]\n"          # 1 block + 1 block overhead = 8 KiB


def big_file_blocks_for(needed_kib):
    """Blocks of a second file so that config.ini plus it need exactly needed_kib (no folders):
    8 KiB (config.ini) + (blocks + 1) * 4 KiB + 16 KiB reserve."""
    blocks = (needed_kib - 8 - 16) // 4 - 1
    assert 8 + (blocks + 1) * 4 + 16 == needed_kib
    return blocks


class SeedArithmetic(unittest.TestCase):
    def test_one_small_file(self):
        e = prep.seed_flash_estimate([("config.ini", b"x")])
        self.assertEqual((e.files, e.dirs, e.data_bytes), (1, 0, 1))
        self.assertEqual(e.needed, 2 * BLOCK + 4 * BLOCK)        # rounded + overhead + reserve

    def test_rounding(self):
        for size, blocks in ((0, 0), (1, 1), (BLOCK, 1), (BLOCK + 1, 2), (10 * BLOCK, 10)):
            e = prep.seed_flash_estimate([("a.jpg", b"\0" * size)])
            self.assertEqual(e.needed, (blocks + 1) * BLOCK + 4 * BLOCK, size)

    def test_folders(self):
        # certs/ and certs/client/: two folders below config_seed/, two blocks each.
        e = prep.seed_flash_estimate([("config.ini", b"x"), ("certs/ca.crt", b"y"),
                                      ("certs/client/key.pem", b"z")])
        self.assertEqual((e.files, e.dirs), (3, 2))
        self.assertEqual(e.needed, 3 * 2 * BLOCK + 2 * 2 * BLOCK + 4 * BLOCK)

    def test_models_and_wlan_skipped(self):
        # The firmware copies neither: models stay on the card, wlan.ini is never seeded.
        e = prep.seed_flash_estimate([("config.ini", b"x"), ("m.tflite", b"\0" * 100000),
                                      ("M.TFL", b"\0" * 100000), ("wlan.ini", b"p"),
                                      ("WLAN.INI.bak", b"p"), ("wlan.ini/x.txt", b"p")])
        self.assertEqual((e.files, e.dirs, e.data_bytes), (1, 0, 1))

    def test_folders_holding_only_skipped_files_count(self):
        # plan_tree() counts every folder it walks into, also one holding only models; a
        # wlan-named folder is skipped with everything below it.
        e = prep.seed_flash_estimate([("config.ini", b"x"), ("old/x.tfl", b"\0" * 100)])
        self.assertEqual((e.files, e.dirs), (1, 1))
        self.assertEqual(e.needed, 2 * BLOCK + 2 * BLOCK + 4 * BLOCK)
        e = prep.seed_flash_estimate([("config.ini", b"x"), ("a/b/m.tflite", b"\0"),
                                      ("a/c/M.TFL", b"\0")])
        self.assertEqual((e.files, e.dirs), (1, 3))             # a, a/b, a/c
        e = prep.seed_flash_estimate([("config.ini", b"x"), ("certs/wlan.ini", b"p"),
                                      ("wlan.ini/sub/x.txt", b"p"), ("WLAN.INI.bak/y", b"p")])
        self.assertEqual((e.files, e.dirs), (1, 1))             # certs only

    def test_many_small_files_count_more_than_bytes(self):
        # 60 one-byte files are 60 bytes, but 60 x 8 KiB in LittleFS: over the limit.
        e = prep.seed_flash_estimate([("f%02d.txt" % i, b"x") for i in range(60)])
        self.assertEqual(e.data_bytes, 60)
        self.assertTrue(e.over)

    def test_limit_is_the_free_space_of_the_partition(self):
        self.assertEqual(prep.SETTINGS_PARTITION_BYTES, 448 * KIB)
        self.assertEqual(prep.SETTINGS_FREE, 440 * KIB)

    def test_boundaries(self):
        free = prep.SETTINGS_FREE
        for needed_kib, over, near in ((180, False, False), (396, False, False),
                                       (400, False, True), (440, False, True),
                                       (444, True, False)):
            e = prep.seed_flash_estimate([("config.ini", CONFIG_INI),
                                          ("ref.jpg", b"\0" * big_file_blocks_for(needed_kib)
                                           * BLOCK)])
            self.assertEqual(e.needed, needed_kib * KIB)
            self.assertEqual((e.over, e.near), (over, near), needed_kib)
            self.assertEqual(e.over, e.needed > free)            # the firmware's own test


class SeedLimits(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="aiote_seed_")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def config_dir(self, needed_kib):
        d = os.path.join(self.tmp, "config%d" % needed_kib)
        os.mkdir(d)
        with open(os.path.join(d, "config.ini"), "wb") as f:
            f.write(CONFIG_INI)
        with open(os.path.join(d, "reference.jpg"), "wb") as f:
            f.write(b"\xff" * (big_file_blocks_for(needed_kib) * BLOCK))
        return d

    def plan(self, needed_kib, **kw):
        return prep.plan_card(10 ** 9, SD_CARD, config_dir=self.config_dir(needed_kib),
                              include_demo=False, **kw)

    def seed_warnings(self, plan):
        return [w for w in plan.warnings if "config_seed" in w]

    def cli(self, *args):
        return subprocess.run([sys.executable, os.path.join(HERE, "prepare_sdcard.py")] +
                              list(args), capture_output=True, text=True,
                              stdin=subprocess.DEVNULL)

    def test_under(self):
        plan = self.plan(200)
        self.assertEqual(plan.seed.needed, 200 * KIB)
        self.assertFalse(plan.seed.over or plan.seed.near)
        self.assertIsNone(plan.seed_error)
        self.assertEqual(self.seed_warnings(plan), [])
        plan.check_writable()
        self.assertIn("(fits)", plan.describe())

    def test_near(self):
        plan = self.plan(420)
        self.assertTrue(plan.seed.near)
        self.assertIsNone(plan.seed_error)
        w = self.seed_warnings(plan)
        self.assertEqual(len(w), 1)
        self.assertIn("within 10% of the limit", w[0])
        plan.check_writable()
        self.assertIn("within 10% of the limit", plan.describe())

    def test_exactly_at_the_limit_is_accepted(self):
        plan = self.plan(440)
        self.assertFalse(plan.seed.over)
        self.assertIsNone(plan.seed_error)

    def test_over(self):
        plan = self.plan(444)
        self.assertTrue(plan.seed.over)
        self.assertIn("too big for the firmware", plan.seed_error)
        self.assertIn("--allow-oversize-seed", plan.seed_error)
        self.assertIn("OVER", plan.describe())
        with self.assertRaises(prep.PrepError):
            plan.check_writable()

        class NoWrites:
            def __getattr__(s, name):
                self.fail("write_card touched the target (%s)" % name)
        with self.assertRaises(prep.PrepError):
            prep.write_card(plan, NoWrites())

    def test_over_allowed(self):
        plan = self.plan(444, allow_oversize_seed=True)
        self.assertTrue(plan.seed.over)
        self.assertIsNone(plan.seed_error)
        w = self.seed_warnings(plan)
        self.assertEqual(len(w), 1)
        self.assertIn("--allow-oversize-seed", w[0])
        plan.check_writable()

    def test_models_never_go_to_the_seed(self):
        # *.tfl and *.tflite (any case) at the top of the config folder go to models/; in a
        # subfolder they are left out (the firmware would not seed them anyway).
        d = self.config_dir(200)
        os.mkdir(os.path.join(d, "old"))
        for rel in ("m.TFL", "n.tflite", os.path.join("old", "x.tfl")):
            with open(os.path.join(d, rel), "wb") as f:
                f.write(b"\0" * 1000)
        files, _, _ = prep.collect_ro_files(SD_CARD, config_dir=d, include_demo=False)
        paths = [p for p, _ in files]
        self.assertIn("models/m.TFL", paths)
        self.assertIn("models/n.tflite", paths)
        self.assertEqual([p for p in paths if p.startswith("config_seed/") and
                          prep.is_model_name(p.rsplit("/", 1)[-1])], [])
        plan = prep.plan_card(10 ** 9, SD_CARD, config_dir=d, include_demo=False)
        self.assertEqual((plan.seed.files, plan.seed.dirs, plan.seed.needed),
                         (2, 0, 200 * KIB))

    def test_no_seed(self):
        plan = prep.plan_card(10 ** 9, SD_CARD, include_demo=False, include_seed=False)
        self.assertIsNone(plan.seed)
        self.assertIn("config_seed/): none", plan.describe())

    def test_cli_plan_only_shows_the_estimate(self):
        r = self.cli("--size", "1GB", "--plan-only", "--no-demo",
                     "--config-dir", self.config_dir(200))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("the firmware estimates 200 KiB (45%) of the 440 KiB free on a freshly "
                      "formatted partition (less if the settings flash already holds files, "
                      "such as an imported wlan.ini)", r.stdout)

    def test_cli_over_refuses(self):
        cfg = self.config_dir(444)
        r = self.cli("--size", "1GB", "--plan-only", "--no-demo", "--config-dir", cfg)
        self.assertEqual(r.returncode, 1)
        self.assertIn("the firmware estimates 444 KiB", r.stdout)
        self.assertIn("error: config_seed/ is too big for the firmware", r.stderr)
        self.assertIn("more than the 440 KiB free on a freshly formatted partition (less if "
                      "the settings flash already holds files", r.stderr)
        self.assertIn("with --from-old-card, copy the old config/ to a folder, trim it, and "
                      "use --config-dir instead", r.stderr)
        self.assertIn("; the card would be refused", r.stderr)
        self.assertNotIn("nothing was written", r.stderr)
        img = os.path.join(self.tmp, "card.img")
        r = self.cli("--size", "1GB", "-q", "--no-demo", "--config-dir", cfg, img)
        self.assertEqual(r.returncode, 1)
        self.assertIn("nothing was written", r.stderr)
        self.assertFalse(os.path.exists(img))

    def fake_device(self, size=10 ** 9):
        """A sparse file standing in for a card (--device with --force); its first MiB is
        0xA5 so a write shows."""
        dev = os.path.join(self.tmp, "fake_card")
        with open(dev, "wb") as f:
            f.write(b"\xa5" * (1024 * KIB))
            f.truncate(size)
        return dev

    def first_mib(self, dev):
        with open(dev, "rb") as f:
            return f.read(1024 * KIB)

    def test_cli_device_refuses_an_oversize_seed_before_asking(self):
        # The plan is shown and the seed refused before the erase confirmation: no
        # "About to ERASE", nothing written, even with every confirmation flag given.
        dev = self.fake_device()
        cfg = self.config_dir(444)
        for extra in ([], ["--expect-size", str(10 ** 9)]):
            r = self.cli("--device", dev, "--force", "--yes-really-erase", "--no-demo",
                         "--config-dir", cfg, *extra)
            self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
            self.assertIn("OVER: the firmware would copy none of it", r.stdout)
            self.assertIn("error: config_seed/ is too big for the firmware", r.stderr)
            self.assertIn("; nothing was written", r.stderr)
            self.assertNotIn("About to ERASE", r.stderr)
            self.assertEqual(self.first_mib(dev), b"\xa5" * (1024 * KIB))

    def test_cli_device_shows_the_plan_before_the_confirmation(self):
        dev = self.fake_device()
        r = subprocess.run([sys.executable, os.path.join(HERE, "prepare_sdcard.py"),
                            "--device", dev, "--force", "--yes-really-erase", "--no-demo",
                            "--config-dir", self.config_dir(200)],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                           stdin=subprocess.DEVNULL)
        # Not on a terminal and no --expect-size: stops at the confirmation, after the plan.
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn("--expect-size", r.stdout)
        plan_at = r.stdout.index("Settings seed (partition 1")
        erase_at = r.stdout.index("About to ERASE")
        self.assertLess(plan_at, erase_at)
        self.assertEqual(self.first_mib(dev), b"\xa5" * (1024 * KIB))

    def test_cli_over_with_override_writes(self):
        img = os.path.join(self.tmp, "card.img")
        r = self.cli("--size", "1GB", "-q", "--no-demo", "--allow-oversize-seed",
                     "--config-dir", self.config_dir(444), img)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("--allow-oversize-seed", r.stderr)
        self.assertTrue(os.path.isfile(img))


class SeedSources(unittest.TestCase):
    """The constants against the firmware's sources, so that a change there fails here."""

    @classmethod
    def setUpClass(cls):
        if not os.path.isfile(SETTINGS_FS) or not os.path.isfile(PARTITIONS):
            raise unittest.SkipTest("firmware sources not found next to the tool")
        with open(SETTINGS_FS) as f:
            cls.src = f.read()
        with open(PARTITIONS) as f:
            cls.parts = f.read()

    def find(self, pattern):
        m = re.search(pattern, self.src)
        self.assertIsNotNone(m, "settings_fs.cpp no longer matches %r" % pattern)
        return m

    def test_block(self):
        m = self.find(r"static const size_t LFS_BLOCK = (\d+);")
        self.assertEqual(int(m.group(1)), prep.LFS_BLOCK)

    def test_folder(self):
        m = self.find(r"S_ISDIR\(st\.st_mode\)\)\s*\{\s*\+\+plan->dirs;\s*"
                      r"plan->flash_needed \+= (\d+) \* LFS_BLOCK;")
        self.assertEqual(int(m.group(1)) * prep.LFS_BLOCK, prep.SEED_DIR_BYTES)

    def test_file(self):
        self.find(r"plan->flash_needed \+= \(\(size_t\)st\.st_size \+ LFS_BLOCK - 1\) / "
                  r"LFS_BLOCK \* LFS_BLOCK \+\s*LFS_BLOCK;")
        self.assertEqual(prep.SEED_FILE_OVERHEAD, prep.LFS_BLOCK)

    def test_reserve_and_comparison(self):
        m = self.find(r"const size_t reserve = (\d+) \* LFS_BLOCK;")
        self.assertEqual(int(m.group(1)) * prep.LFS_BLOCK, prep.SEED_RESERVE)
        self.find(r"if \(plan\.flash_needed \+ reserve > free_bytes\)")

    def test_models_skipped(self):
        self.find(r'return ext == "tfl" \|\| ext == "tflite";')

    def test_partition_size(self):
        m = re.search(r"^settings,\s*data,\s*littlefs,\s*\w+,\s*(\d+)K", self.parts, re.M)
        self.assertIsNotNone(m, "no settings partition in partitions.csv")
        self.assertEqual(int(m.group(1)) * KIB, prep.SETTINGS_PARTITION_BYTES)


if __name__ == "__main__":
    unittest.main()
