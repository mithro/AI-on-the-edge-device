#!/usr/bin/env python3
"""Prepare an SD card (or a card image file) for the AI-on-the-Edge storage split.

Layout (see STORAGE_DESIGN.md, "Card layout"):

  MBR, three primary partitions, each starting on a 4 MiB boundary:
    1  FAT16  AIOTE_RO   64 MiB   html/, models/, config_seed/, demo/   (firmware: read only)
    2  FAT32  AIOTE_LOG  256 MiB  log/manifest.txt + preallocated text slot files
    3  FAT32  AIOTE_IMG  rest     manifest.txt + preallocated image slot files, tmp/

Every preallocated file is zero filled and is one contiguous run of clusters: the volumes are
built from scratch and clusters are handed out strictly in order, then checked again.

By default this writes an image FILE (sparse, so an 8 GB image takes seconds). Writing to a
real card needs --device PATH --yes-really-erase.
"""

import argparse
import os
import re
import stat
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fatfs  # noqa: E402
from fatfs import MIB, SECTOR, FatBuilder, FatError, FatGeometry, ceil_div, fmt_size  # noqa: E402

ALIGN = 4 * MIB                     # partition and data-region alignment (SD allocation unit)
P1_START = 4 * MIB
MAX_IMAGE_SLOTS = 1000000           # NNNNNN six digits, DDD three digits
FILES_PER_DIR = 1000
MAX_TEXT_SLOTS = 100                # slot_NN.txt two digits

PTYPE_FAT16_LBA = 0x0E
PTYPE_FAT32_LBA = 0x0C

DEFAULT_TEXT = ["message=32x4MiB", "data=32x1MiB", "images=32x1MiB"]
DEFAULT_IMAGE = ["roi=16KiB@75", "raw=256KiB@25"]

KIND_RE = re.compile(r"^[a-z][a-z0-9_]{0,7}$")


class PrepError(Exception):
    pass


# ---------------------------------------------------------------------------------------------
# Kind specs

class TextKind:
    def __init__(self, name, slots, slot_bytes):
        self.name, self.slots, self.slot_bytes = name, slots, slot_bytes

    @property
    def dir(self):
        return "log/" + self.name

    def slot_path(self, i):
        return "%s/slot_%02d.txt" % (self.dir, i)

    def manifest_line(self):
        return "kind=%s dir=%s slots=%d bytes=%d ext=txt\n" % (
            self.name, self.dir, self.slots, self.slot_bytes)


class ImageKind:
    def __init__(self, name, slot_bytes, percent=None, slots=None):
        self.name, self.slot_bytes, self.percent, self.slots = name, slot_bytes, percent, slots

    @property
    def dir(self):
        return self.name

    def slot_path(self, i):
        return "%s/%03d/%06d.jpg" % (self.dir, i // FILES_PER_DIR, i)

    def manifest_line(self):
        return "kind=%s dir=%s slots=%d bytes=%d ext=jpg\n" % (
            self.name, self.dir, self.slots, self.slot_bytes)


def parse_text_kind(spec):
    """'message=32x4MiB' -> TextKind."""
    m = re.match(r"^([^=]+)=(\d+)x(.+)$", spec)
    if not m:
        raise PrepError("bad --text %r, use NAME=COUNTxSIZE, e.g. message=32x4MiB" % spec)
    name, count, size = m.group(1), int(m.group(2)), fatfs.parse_size(m.group(3))
    if not KIND_RE.match(name):
        raise PrepError("text kind name %r must be 1-8 chars of a-z 0-9 _" % name)
    if not 1 <= count <= MAX_TEXT_SLOTS:
        raise PrepError("text kind %s: 1..%d slots" % (name, MAX_TEXT_SLOTS))
    if size < 4096 or size % 4096:
        raise PrepError("text kind %s: slot size must be a multiple of 4 KiB" % name)
    return TextKind(name, count, size)


def parse_image_kind(spec):
    """'roi=16KiB@75' (percent of the free bytes) or 'roi=16KiBx5000' (fixed count)."""
    m = re.match(r"^([^=]+)=([^@x]+)(?:@(\d+(?:\.\d+)?)|x(\d+))$", spec)
    if not m:
        raise PrepError("bad --image %r, use NAME=SIZE@PERCENT or NAME=SIZExCOUNT" % spec)
    name, size = m.group(1), fatfs.parse_size(m.group(2))
    if not KIND_RE.match(name) or name in ("tmp", "manifest"):
        raise PrepError("image kind name %r must be 1-8 chars of a-z 0-9 _ (not tmp)" % name)
    if size < SECTOR or size % SECTOR:
        raise PrepError("image kind %s: slot size must be a multiple of 512" % name)
    if m.group(3) is not None:
        pct = float(m.group(3))
        if not 0 < pct <= 100:
            raise PrepError("image kind %s: percent must be 1..100" % name)
        return ImageKind(name, size, percent=pct)
    count = int(m.group(4))
    if not 1 <= count <= MAX_IMAGE_SLOTS:
        raise PrepError("image kind %s: 1..%d slots" % (name, MAX_IMAGE_SLOTS))
    return ImageKind(name, size, slots=count)


# ---------------------------------------------------------------------------------------------
# Partition 1 contents

def collect_ro_files(sd_card_dir, html_dir=None, config_dir=None, include_demo=True,
                     include_seed=True):
    """Returns ([(path on P1, bytes)], [warnings])."""
    files = []
    warnings = []
    html_dir = html_dir or os.path.join(sd_card_dir, "html")
    if not os.path.isdir(html_dir):
        raise PrepError("no html directory at %s" % html_dir)

    def add_tree(src, dst, skip=None):
        for root, dirs, names in os.walk(src):
            dirs[:] = sorted(d for d in dirs if not d.startswith("."))
            for n in sorted(names):
                full = os.path.join(root, n)
                if n.startswith(".") or (skip and skip(full)):
                    continue
                rel = os.path.relpath(full, src).replace(os.sep, "/")
                with open(full, "rb") as f:
                    files.append((dst + "/" + rel, f.read()))

    add_tree(html_dir, "html")

    models = {}
    up_cfg = os.path.join(sd_card_dir, "config")
    for src in (up_cfg, config_dir):
        if not src or not os.path.isdir(src):
            continue
        for n in sorted(os.listdir(src)):
            if n.lower().endswith(".tflite") and os.path.isfile(os.path.join(src, n)):
                with open(os.path.join(src, n), "rb") as f:
                    data = f.read()
                if n in models and models[n] != data:
                    warnings.append("model %s from %s replaces the sd-card/ copy" % (n, src))
                models[n] = data
    for n in sorted(models):
        files.append(("models/" + n, models[n]))

    if include_seed:
        seed_src = config_dir or up_cfg
        if config_dir and not os.path.isfile(os.path.join(config_dir, "config.ini")):
            raise PrepError("--config-dir %s has no config.ini" % config_dir)
        if os.path.isdir(seed_src):
            before = len(files)
            add_tree(seed_src, "config_seed",
                     skip=lambda p: p.lower().endswith(".tflite"))
            seed_bytes = sum(len(d) for _, d in files[before:])
            if seed_bytes > 400 * 1024:
                warnings.append("config_seed is %s; the settings flash partition is 448 KiB"
                                % fmt_size(seed_bytes))

    demo = os.path.join(sd_card_dir, "demo")
    if include_demo and os.path.isdir(demo):
        add_tree(demo, "demo")
    return files, warnings


# ---------------------------------------------------------------------------------------------
# Planning

class PartPlan:
    def __init__(self, index, label, fat_type, ptype, first_lba, sectors, builder):
        self.index, self.label, self.fat_type, self.ptype = index, label, fat_type, ptype
        self.first_lba, self.sectors, self.builder = first_lba, sectors, builder

    @property
    def offset(self):
        return self.first_lba * SECTOR

    @property
    def size(self):
        return self.sectors * SECTOR


class CardPlan:
    def __init__(self, card_bytes, parts, text_kinds, image_kinds, warnings, disk_id):
        self.card_bytes, self.parts = card_bytes, parts
        self.text_kinds, self.image_kinds = text_kinds, image_kinds
        self.warnings, self.disk_id = warnings, disk_id

    def mbr(self):
        return fatfs.build_mbr([(p.ptype, p.first_lba, p.sectors) for p in self.parts],
                               self.disk_id)

    def describe(self):
        lines = ["Card %s (%d bytes)" % (fmt_size(self.card_bytes), self.card_bytes)]
        lines.append("  #  start      size        FS     label      cluster  free")
        for p in self.parts:
            b = p.builder
            lines.append("  %d  %-9s  %-10s  FAT%d  %-9s  %-7s  %s" % (
                p.index, fmt_size(p.offset), fmt_size(p.size), p.fat_type, p.label,
                fmt_size(b.geo.cluster_bytes), fmt_size(b.free_clusters * b.geo.cluster_bytes)))
        lines.append("  Text slots (partition 2, /sdcard/log/<kind>/slot_NN.txt):")
        for k in self.text_kinds:
            lines.append("    %-8s %4d x %-8s = %s" % (
                k.name, k.slots, fmt_size(k.slot_bytes), fmt_size(k.slots * k.slot_bytes)))
        lines.append("  Image slots (partition 3, /sdcard/img/<kind>/DDD/NNNNNN.jpg):")
        for k in self.image_kinds:
            lines.append("    %-8s %7d x %-8s = %s" % (
                k.name, k.slots, fmt_size(k.slot_bytes), fmt_size(k.slots * k.slot_bytes)))
        return "\n".join(lines)


def _vol_id():
    return struct.unpack("<I", os.urandom(4))[0]


def _dir_clusters_for(count, cb):
    """Clusters used by the directories of an image kind with `count` slots."""
    ndirs = ceil_div(count, FILES_PER_DIR)
    full = ceil_div((FILES_PER_DIR + 3) * 32, cb)
    total = ceil_div((ndirs + 3) * 32, cb)            # the kind directory
    if ndirs:
        last = count - (ndirs - 1) * FILES_PER_DIR
        total += (ndirs - 1) * full + ceil_div((last + 3) * 32, cb)
    return total


def build_p1(sectors, first_lba, files, stamp, prepared_txt):
    cb = fatfs.choose_cluster_bytes(16, sectors, 4096, ALIGN)
    geo = FatGeometry(16, sectors, cb, ALIGN, hidden_sectors=first_lba)
    b = FatBuilder(geo, "AIOTE_RO", _vol_id(), stamp)
    for d in ("html", "models", "config_seed"):
        b.mkdir(d)
    for path, data in files:
        b.add_file(path, data=data)
    b.add_file("prepared.txt", data=prepared_txt)
    b.layout()
    return b


def build_p2(sectors, first_lba, text_kinds, stamp):
    cb = fatfs.choose_cluster_bytes(32, sectors, 4096, ALIGN)
    geo = FatGeometry(32, sectors, cb, ALIGN, hidden_sectors=first_lba)
    b = FatBuilder(geo, "AIOTE_LOG", _vol_id(), stamp)
    b.add_file("log/manifest.txt", data="".join(k.manifest_line() for k in text_kinds).encode())
    for k in text_kinds:
        b.mkdir(k.dir)
    for k in text_kinds:
        for i in range(k.slots):
            # The first slot of each kind starts on a 4 MiB boundary; slot sizes are multiples
            # of 4 KiB, so every slot (and every 4 KiB write block) is 4 KiB aligned.
            b.add_file(k.slot_path(i), size=k.slot_bytes, align=ALIGN if i == 0 else 0)
    b.layout()
    return b


def build_p3(sectors, first_lba, image_kinds, reserve_bytes, stamp):
    smallest = min(k.slot_bytes for k in image_kinds)
    pref = 16 * 1024
    while pref > smallest and pref > SECTOR:
        pref //= 2
    cb = fatfs.choose_cluster_bytes(32, sectors, pref, ALIGN)
    geo = FatGeometry(32, sectors, cb, ALIGN, hidden_sectors=first_lba)
    reserve = ceil_div(reserve_bytes, cb)
    align_waste = (len(image_kinds) + 1) * ceil_div(ALIGN, cb)
    avail = geo.clusters - reserve - align_waste - 64
    fixed = [k for k in image_kinds if k.percent is None]
    shared = [k for k in image_kinds if k.percent is not None]
    for k in fixed:
        avail -= k.slots * ceil_div(k.slot_bytes, cb) + _dir_clusters_for(k.slots, cb)
    if avail < 0:
        raise PrepError("fixed image slot counts do not fit in partition 3")
    if sum(k.percent for k in shared) > 100.0001:
        raise PrepError("image kind percentages add up to more than 100")
    scale = 1.0
    for _ in range(40):
        for k in shared:
            per = ceil_div(k.slot_bytes, cb) + 33.0 / cb
            budget = avail * k.percent / 100.0 * scale
            k.slots = min(MAX_IMAGE_SLOTS, max(0, int(budget / per)))
            while k.slots and k.slots * ceil_div(k.slot_bytes, cb) + \
                    _dir_clusters_for(k.slots, cb) > budget:
                k.slots -= 1
        if any(k.slots < 1 for k in image_kinds):
            raise PrepError("partition 3 is too small for the image kinds")
        b = FatBuilder(geo, "AIOTE_IMG", _vol_id(), stamp)
        b.add_file("manifest.txt",
                   data="".join(k.manifest_line() for k in image_kinds).encode())
        b.mkdir("tmp")
        for k in image_kinds:
            for d in range(ceil_div(k.slots, FILES_PER_DIR)):
                b.mkdir("%s/%03d" % (k.dir, d))
        for k in image_kinds:
            for i in range(k.slots):
                b.add_file(k.slot_path(i), size=k.slot_bytes, align=ALIGN if i == 0 else 0)
        try:
            b.layout()
        except FatError:
            scale *= 0.995
            continue
        if b.free_clusters >= reserve:
            return b
        scale *= 0.995
    raise PrepError("could not fit the image slots into partition 3")


def plan_card(card_bytes, sd_card_dir, html_dir=None, config_dir=None, ro_mib=64, log_mib=256,
              text_specs=None, image_specs=None, img_free_mib=32, include_demo=True,
              include_seed=True, stamp=None):
    stamp = time.time() if stamp is None else stamp
    card_bytes -= card_bytes % SECTOR
    text_kinds = [parse_text_kind(s) for s in (text_specs or DEFAULT_TEXT)]
    image_kinds = [parse_image_kind(s) for s in (image_specs or DEFAULT_IMAGE)]
    for kinds, what in ((text_kinds, "text"), (image_kinds, "image")):
        names = [k.name for k in kinds]
        if len(set(names)) != len(names):
            raise PrepError("duplicate %s kind names" % what)
    for k in image_kinds:
        if k.slot_bytes < 4096:
            raise PrepError("image kind %s: slot size below 4 KiB is too small for a JPEG"
                            % k.name)

    p1_size = ro_mib * MIB
    p2_start = P1_START + p1_size
    p2_size = log_mib * MIB
    p3_start = p2_start + p2_size
    if ro_mib % 4 or log_mib % 4:
        raise PrepError("--ro-mib and --log-mib must be multiples of 4")
    p3_size = (card_bytes - p3_start) // ALIGN * ALIGN
    if p3_size < 64 * MIB:
        raise PrepError("card of %s is too small (partition 3 would be %s)"
                        % (fmt_size(card_bytes), fmt_size(max(p3_size, 0))))
    warnings = []

    files, w = collect_ro_files(sd_card_dir, html_dir, config_dir, include_demo, include_seed)
    warnings += w
    prepared = ("created=%s\ntool=tools/sdcard/prepare_sdcard.py\ncard_bytes=%d\n"
                % (time.strftime("%Y-%m-%dT%H:%M:%S%z", time.localtime(stamp)), card_bytes))
    try:
        b1 = build_p1(p1_size // SECTOR, P1_START // SECTOR, files, stamp, prepared.encode())
    except FatError as e:
        raise PrepError("partition 1 (%s): %s; try a bigger --ro-mib" % (fmt_size(p1_size), e))
    try:
        b2 = build_p2(p2_size // SECTOR, p2_start // SECTOR, text_kinds, stamp)
    except FatError as e:
        raise PrepError("partition 2 (%s): %s; try a bigger --log-mib or fewer text slots"
                        % (fmt_size(p2_size), e))
    b3 = build_p3(p3_size // SECTOR, p3_start // SECTOR, image_kinds, img_free_mib * MIB,
                  stamp)
    parts = [
        PartPlan(1, "AIOTE_RO", 16, PTYPE_FAT16_LBA, P1_START // SECTOR, p1_size // SECTOR, b1),
        PartPlan(2, "AIOTE_LOG", 32, PTYPE_FAT32_LBA, p2_start // SECTOR, p2_size // SECTOR, b2),
        PartPlan(3, "AIOTE_IMG", 32, PTYPE_FAT32_LBA, p3_start // SECTOR, p3_size // SECTOR, b3),
    ]
    for k in image_kinds:
        if k.percent is not None and k.slots >= MAX_IMAGE_SLOTS:
            warnings.append("image kind %s is capped at %d slots; the rest of partition 3 "
                            "stays free (use a bigger slot size)" % (k.name, MAX_IMAGE_SLOTS))
    for p in parts:
        if p.builder.geo.fat_type != p.fat_type:
            raise PrepError("internal: partition %d has the wrong FAT type" % p.index)
    return CardPlan(card_bytes, parts, text_kinds, image_kinds, warnings, _vol_id())


# ---------------------------------------------------------------------------------------------
# Targets

class ImageTarget:
    """A new sparse image file. Zero ranges need no write: they are holes."""

    def __init__(self, path, size, force=False):
        if os.path.exists(path) and not force:
            raise PrepError("%s exists (use --force to replace it)" % path)
        if os.path.exists(path) and not stat.S_ISREG(os.stat(path).st_mode):
            raise PrepError("%s is not a regular file; use --device for a card" % path)
        self.path = path
        self.fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
        os.ftruncate(self.fd, size)
        self.size = size

    def write(self, off, data):
        if off + len(data) > self.size:
            raise PrepError("internal: write beyond the end of the image")
        os.pwrite(self.fd, data, off)

    def zero(self, off, length):
        pass  # freshly truncated file: already reads as zero

    def close(self):
        os.fsync(self.fd)
        os.close(self.fd)


class DeviceTarget:
    """A real card (or, for testing, an existing regular file): every zero range is written."""

    CHUNK = 4 * MIB

    def __init__(self, path, allow_large=False, allow_fixed=False, quiet=False):
        st = os.stat(path)
        self.path = path
        self.quiet = quiet
        self.is_block = stat.S_ISBLK(st.st_mode)
        if not self.is_block and not stat.S_ISREG(st.st_mode):
            raise PrepError("%s is neither a block device nor a regular file" % path)
        if self.is_block:
            check_device_safe(path, allow_fixed)
        flags = os.O_RDWR | (os.O_EXCL if self.is_block else 0)
        try:
            self.fd = os.open(path, flags)
        except OSError as e:
            raise PrepError("cannot open %s for writing: %s (mounted or in use?)" % (path, e))
        self.size = os.lseek(self.fd, 0, os.SEEK_END)
        if self.size > 64 * 1024 ** 3 and not allow_large:
            os.close(self.fd)
            raise PrepError("%s is %s; refusing a device over 64 GiB without --allow-large"
                            % (path, fmt_size(self.size)))
        self.zero_total = 0
        self.zero_done = 0
        self._last_pct = -1

    def write(self, off, data):
        os.pwrite(self.fd, data, off)

    def zero(self, off, length):
        buf = bytes(self.CHUNK)
        end = off + length
        while off < end:
            n = min(self.CHUNK, end - off)
            os.pwrite(self.fd, buf[:n] if n < self.CHUNK else buf, off)
            off += n
            self.zero_done += n
            self._progress()

    def _progress(self):
        if self.quiet or not self.zero_total:
            return
        pct = int(100 * self.zero_done / self.zero_total)
        if pct != self._last_pct and pct % 5 == 0:
            self._last_pct = pct
            print("  zero fill %3d%% (%s of %s)"
                  % (pct, fmt_size(self.zero_done), fmt_size(self.zero_total)),
                  file=sys.stderr, flush=True)

    def close(self):
        os.fsync(self.fd)
        if self.is_block:
            try:
                import fcntl
                fcntl.ioctl(self.fd, 0x125F)  # BLKRRPART: re-read the partition table
            except OSError:
                pass
        os.close(self.fd)


def check_device_safe(path, allow_fixed):
    real = os.path.realpath(path)
    name = os.path.basename(real)
    with open("/proc/mounts") as f:
        for line in f:
            src = line.split()[0]
            if src.startswith("/dev/") and os.path.realpath(src).startswith(real):
                raise PrepError("%s is mounted (%s); unmount it first" % (src, line.split()[1]))
    sysdir = "/sys/class/block/%s" % name
    if os.path.exists(os.path.join(sysdir, "partition")):
        raise PrepError("%s is a partition; give the whole card, e.g. /dev/sdX or /dev/mmcblkN"
                        % path)
    removable = "0"
    try:
        with open(os.path.join(sysdir, "removable")) as f:
            removable = f.read().strip()
    except OSError:
        pass
    if removable != "1" and not name.startswith("mmcblk") and not allow_fixed:
        raise PrepError("%s does not look like a removable card; use --allow-fixed if sure"
                        % path)


def write_card(plan, target):
    card = plan.card_bytes
    target.write(0, plan.mbr())
    zeros = [(SECTOR, P1_START - SECTOR)]           # old partition tables, GPT header
    if card > 2 * MIB:
        tail = card - MIB                              # backup GPT lives in the last sectors
        last_end = plan.parts[-1].offset + plan.parts[-1].size
        zeros.append((max(tail, last_end), card - max(tail, last_end)))
    writes = []
    for p in plan.parts:
        w, z = p.builder.render()
        writes += [(p.offset + off, data) for off, data in w]
        zeros += [(p.offset + off, ln) for off, ln in z]
    if isinstance(target, DeviceTarget):
        target.zero_total = sum(ln for _, ln in zeros)
    for off, ln in zeros:
        if ln > 0:
            target.zero(off, ln)
    for off, data in writes:
        target.write(off, data)


# ---------------------------------------------------------------------------------------------
# CLI

def main(argv=None):
    here = os.path.dirname(os.path.abspath(__file__))
    default_sd = os.path.normpath(os.path.join(here, "..", "..", "sd-card"))
    ap = argparse.ArgumentParser(
        description="Build an AI-on-the-Edge card image (default) or write a card.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="Sizes: KiB/MiB/GiB (or K/M/G) are binary, KB/MB/GB are decimal.\n"
               "Example: %(prog)s --size 2GB --config-dir ~/camera-config card.img")
    ap.add_argument("output", nargs="?", metavar="IMAGE", help="image file to create")
    ap.add_argument("--size", help="card size for an image file, e.g. 1977614336, 2GB, 8GB")
    ap.add_argument("--device", help="write to this card device (needs --yes-really-erase)")
    ap.add_argument("--yes-really-erase", action="store_true",
                    help="confirm that everything on --device is destroyed")
    ap.add_argument("--allow-large", action="store_true", help="allow a device over 64 GiB")
    ap.add_argument("--allow-fixed", action="store_true",
                    help="allow a device not reported as removable")
    ap.add_argument("--force", action="store_true", help="replace an existing image file")
    ap.add_argument("--plan-only", action="store_true", help="print the layout, write nothing")
    ap.add_argument("--sd-card-dir", default=default_sd,
                    help="the repo's sd-card/ folder (default %(default)s)")
    ap.add_argument("--html-dir", help="web pages (default <sd-card-dir>/html)")
    ap.add_argument("--config-dir",
                    help="a camera's config folder (config.ini, ref*.jpg, certs/); copied to "
                         "config_seed/ on partition 1, its *.tflite to models/. "
                         "Default: <sd-card-dir>/config")
    ap.add_argument("--no-seed", action="store_true", help="no config_seed/ on partition 1")
    ap.add_argument("--no-demo", action="store_true", help="leave out demo/")
    ap.add_argument("--ro-mib", type=int, default=64, help="partition 1 size (default 64)")
    ap.add_argument("--log-mib", type=int, default=256, help="partition 2 size (default 256)")
    ap.add_argument("--text", action="append", metavar="KIND=COUNTxSIZE",
                    help="text slot kind; repeat; replaces the defaults %s"
                    % " ".join(DEFAULT_TEXT))
    ap.add_argument("--image", action="append", dest="image_specs",
                    metavar="KIND=SIZE@PCT|KIND=SIZExCOUNT",
                    help="image slot kind; repeat; replaces the defaults %s"
                    % " ".join(DEFAULT_IMAGE))
    ap.add_argument("--roi-percent", type=float,
                    help="with the default image kinds: share of partition 3 bytes for roi "
                         "(default 75; raw gets the rest)")
    ap.add_argument("--img-free-mib", type=int, default=32,
                    help="free space kept on partition 3 for tmp/ work files (default 32)")
    ap.add_argument("-q", "--quiet", action="store_true")
    args = ap.parse_args(argv)

    try:
        image_specs = args.image_specs
        if args.roi_percent is not None:
            if args.image_specs:
                raise PrepError("--roi-percent only works with the default image kinds")
            if not 0 < args.roi_percent < 100:
                raise PrepError("--roi-percent must be between 0 and 100")
            image_specs = ["roi=16KiB@%g" % args.roi_percent,
                           "raw=256KiB@%g" % (100 - args.roi_percent)]
        if args.device and args.output:
            raise PrepError("give either an image file or --device, not both")
        target = None
        if args.device:
            if not args.yes_really_erase and not args.plan_only:
                raise PrepError("--device erases the whole card; add --yes-really-erase")
            if args.size:
                raise PrepError("--size is taken from the device")
            if args.plan_only:
                fd = os.open(args.device, os.O_RDONLY)
                card_bytes = os.lseek(fd, 0, os.SEEK_END)
                os.close(fd)
            else:
                target = DeviceTarget(args.device, args.allow_large, args.allow_fixed,
                                      args.quiet)
                card_bytes = target.size
        else:
            if not args.size:
                raise PrepError("--size is needed for an image file")
            if not args.output and not args.plan_only:
                raise PrepError("give an image file name (or --device)")
            card_bytes = fatfs.parse_size(args.size)

        plan = plan_card(card_bytes, args.sd_card_dir, args.html_dir, args.config_dir,
                         args.ro_mib, args.log_mib, args.text, image_specs, args.img_free_mib,
                         not args.no_demo, not args.no_seed)
        for w in plan.warnings:
            print("warning: " + w, file=sys.stderr)
        if not args.quiet:
            print(plan.describe())
        if args.plan_only:
            return 0
        if target is None:
            target = ImageTarget(args.output, plan.card_bytes, args.force)
        t0 = time.time()
        try:
            write_card(plan, target)
        finally:
            target.close()
        if not args.quiet:
            print("Written to %s in %.1f s" % (args.device or args.output, time.time() - t0))
        # Check what was written, straight from the target.
        import read_card
        problems = read_card.verify_path(args.device or args.output, quiet=True)
        if problems:
            for p in problems:
                print("VERIFY: " + p, file=sys.stderr)
            return 2
        if not args.quiet:
            print("Verified: MBR, manifests, sizes and contiguity of every slot file.")
        return 0
    except (PrepError, FatError, ValueError, OSError) as e:
        print("error: %s" % e, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
