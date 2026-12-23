#!/usr/bin/env python3
"""Prepare an SD card (or a card image file) for the AI-on-the-Edge storage split.

Layout (see STORAGE_DESIGN.md, "Card layout"):

  MBR, three primary partitions, each starting on a 4 MiB boundary:
    1  FAT16  AIOTE_RO   64 MiB   html/, models/, config_seed/, demo/   (firmware: read only)
    2  FAT32  AIOTE_LOG  256 MiB  log/manifest.txt + preallocated text slot files
    3  FAT32  AIOTE_IMG  rest     manifest.txt + preallocated image slot files, tmp/

Every preallocated file is one contiguous run of clusters: the volumes are built from scratch
and clusters are handed out strictly in order, then checked again. Text slots are zero filled;
image slots are zero filled in an image file (free: holes) but, by default, not on a card.

By default this writes an image FILE (sparse, so an 8 GB image takes seconds). Writing to a
real card needs --device PATH --yes-really-erase, then typing the device name (or
--expect-size BYTES when not run from a terminal).
"""

import argparse
import errno
import fnmatch
import math
import os
import re
import stat
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import cardfmt  # noqa: E402
import fatfs  # noqa: E402
from fatfs import (MIB, SECTOR, FatBuilder, FatError, FatGeometry, FatVolume,  # noqa: E402
                   ceil_div, fmt_size)

ALIGN = 4 * MIB                     # partition and data-region alignment (SD allocation unit)
P1_START = 4 * MIB
MAX_IMAGE_SLOTS = cardfmt.MAX_SLOTS  # NNNNNN six digits, DDD three digits
FILES_PER_DIR = 1000
MAX_TEXT_SLOTS = cardfmt.MAX_TEXT_SLOTS  # slot_NN.txt, slot_NNN.txt from 100 (both 8.3 names)
MAX_TEXT_BYTES = cardfmt.MAX_TEXT_BYTES     # the firmware's caps (manifest.cpp)
MAX_IMAGE_BYTES = cardfmt.MAX_IMAGE_BYTES
MIN_IMAGE_BYTES = 4096              # the firmware takes 1 KiB; a JPEG needs more

PTYPE_FAT16_LBA = 0x0E
PTYPE_FAT32_LBA = 0x0C

DEFAULT_TEXT = ["message=32x4MiB", "data=32x1MiB", "images=auto"]
DEFAULT_IMAGE = ["roi=16KiB@75", "raw=256KiB@25"]
DEFAULT_LOG_MIB = 256

# "images=auto": the image index is sized from the image slots (STORAGE_DESIGN.md, "Image index
# size"). It must keep an index line for every image the slots still hold (an image whose line
# is gone cannot be found or read), and a day's lines must fit one slot at the fastest rounds.
DEFAULT_ROUND_MINUTES = 5.0          # expected interval between rounds: days the slots hold
DEFAULT_MIN_ROUND_MINUTES = 1.0      # shortest supported interval: lines per day, slot size
DEFAULT_ROIS_PER_ROUND = 12          # "roi" images per round; every other kind 1 per round
INDEX_LINE_BYTES = 80                # "<time>,<kind>,<slot>,<length>,<name>\n": about 70 bytes
                                     # with ClassFlowImage's names ("digit/3_main_dig1_<time>.jpg")
INDEX_DAY_HEADROOM = 1.25            # more days than the slots hold at the expected rate
INDEX_SPARE_SLOTS = 2                # today (partly filled) and tomorrow (cleared ahead)
INDEX_MIN_SLOTS = 7
INDEX_SLOT_STEP = 64 * 1024

KIND_RE = re.compile(r"^[a-z][a-z0-9_]{0,7}$")

# config_seed/ against the flash settings partition. The firmware copies config_seed/ into its
# LittleFS "settings" partition on first boot only if its own estimate fits; otherwise it copies
# nothing and runs unconfigured. These mirror code/components/jomjol_storage/settings_fs.cpp
# (plan_tree() and settings_fs_seed_from_card()) and code/partitions.csv; test_seed_size.py
# checks them against those sources.
LFS_BLOCK = 4096                          # settings_fs.cpp LFS_BLOCK
SEED_FILE_OVERHEAD = LFS_BLOCK            # per file: one block of metadata/slack
SEED_DIR_BYTES = 2 * LFS_BLOCK            # per folder: its metadata pair
SEED_RESERVE = 4 * LFS_BLOCK              # room for config.ini edits and LittleFS itself
SETTINGS_PARTITION_BYTES = 448 * 1024     # partitions.csv "settings, data, littlefs, ..., 448K"
SETTINGS_FRESH_USED = 2 * LFS_BLOCK       # a freshly formatted LittleFS: the superblock pair
SETTINGS_FREE = SETTINGS_PARTITION_BYTES - SETTINGS_FRESH_USED   # 440 KiB free to seed into
FREE_NOTE = ("free on a freshly formatted partition (less if the settings flash already holds "
             "files, such as an imported wlan.ini)")
SEED_NEAR_FRACTION = 0.10                 # warn when within 10% of SETTINGS_FREE


class PrepError(Exception):
    pass


# ---------------------------------------------------------------------------------------------
# Kind specs

class TextKind:
    def __init__(self, name, slots, slot_bytes, auto=False):
        self.name, self.slots, self.slot_bytes = name, slots, slot_bytes
        self.auto = auto          # images=auto: slots and slot_bytes set by size_index()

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
    """'message=32x4MiB' -> TextKind; 'images=auto' -> the image index, sized later."""
    if spec == cardfmt.INDEX_KIND + "=auto":
        return TextKind(cardfmt.INDEX_KIND, 0, 0, auto=True)
    m = re.match(r"^([^=]+)=(\d+)x(.+)$", spec)
    if not m:
        raise PrepError("bad --text %r, use NAME=COUNTxSIZE, e.g. message=32x4MiB (or "
                        "images=auto)" % spec)
    name, count, size = m.group(1), int(m.group(2)), fatfs.parse_size(m.group(3))
    if not KIND_RE.match(name):
        raise PrepError("text kind name %r must be 1-8 chars of a-z 0-9 _" % name)
    if not 1 <= count <= MAX_TEXT_SLOTS:
        raise PrepError("text kind %s: 1..%d slots" % (name, MAX_TEXT_SLOTS))
    if size < 4096 or size % 4096:
        raise PrepError("text kind %s: slot size must be a multiple of 4 KiB" % name)
    if size > MAX_TEXT_BYTES:
        raise PrepError("text kind %s: slot size %s is over the firmware's limit of %s"
                        % (name, fmt_size(size), fmt_size(MAX_TEXT_BYTES)))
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
    if size < MIN_IMAGE_BYTES:
        raise PrepError("image kind %s: slot size below %s is too small for a JPEG"
                        % (name, fmt_size(MIN_IMAGE_BYTES)))
    if size > MAX_IMAGE_BYTES:
        raise PrepError("image kind %s: slot size %s is over the firmware's limit of %s"
                        % (name, fmt_size(size), fmt_size(MAX_IMAGE_BYTES)))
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

def is_wlan_file(path):
    """wlan.ini and its copies (wlan.ini.bak, WLANIN~1.BAK, ...), any case, as any component of
    the path: the firmware's own test (wlan_secret_path.cpp isWlanSecretFile, mirrored in
    cardfmt.py).
    They hold the WiFi and HTTP passwords and never go to partition 1: it is read only to the
    firmware, so it could never delete them, and the firmware ignores them there anyway."""
    return cardfmt.is_wlan_secret_path(path)


class SeedEstimate:
    """The firmware's estimate of the settings flash a config_seed/ needs (see LFS_BLOCK)."""

    def __init__(self, files, dirs, data_bytes, needed, free=SETTINGS_FREE):
        self.files, self.dirs, self.data_bytes = files, dirs, data_bytes
        self.needed = needed        # flash_needed + SEED_RESERVE, as the firmware compares it
        self.free = free

    @property
    def over(self):
        """The firmware would refuse this seed (settings_fs.cpp: flash_needed + reserve >
        free)."""
        return self.needed > self.free

    @property
    def near(self):
        """Accepted, but within SEED_NEAR_FRACTION of the limit."""
        return not self.over and self.needed > self.free * (1 - SEED_NEAR_FRACTION)

    def describe(self):
        return ("%d file(s) in %d folder(s), %s of data; the firmware estimates %s (%d%%) of "
                "the %s %s"
                % (self.files, self.dirs, fmt_size(self.data_bytes), fmt_size(self.needed),
                   self.needed * 100 // self.free, fmt_size(self.free), FREE_NOTE))


def is_model_name(name):
    """settings_fs.cpp is_model_file(): *.tfl and *.tflite (any case) are never seeded."""
    _, dot, ext = name.rpartition(".")
    return bool(dot) and ext.lower() in ("tfl", "tflite")


# The firmware's whitespace (Helper.cpp ctype_space()) and ZerlegeZeile()'s default delimiters.
_FW_BLANKS = " \t\r\n\x0b"
_FW_DELIMS = " =, \t"      # the order matters: see fw_split_line()
# The sections whose Model key the flow reads (ClassFlowControll.cpp CreateClassFlow() makes a
# ClassFlowCNNGeneral for them; its ReadParameter() takes them). "[Digit]" is not one: no flow
# is made for it, so its lines are never read.
FLOW_MODEL_SECTIONS = ("[ANALOG]", "[DIGITS]")


def _fw_upper(s):
    """Helper.cpp toUpper(): ASCII letters only."""
    return "".join(c.upper() if c < "\x80" else c for c in s)


def fw_split_line(line):
    """Helper.cpp ZerlegeZeile(line) with its default delimiters " =, \\t".

    A line holding "password" or "Token" (case sensitive) is split at its first '=' only, into
    two blank-trimmed halves; with no '=' both halves are the whole line. Any other line is
    trimmed of blanks and delimiters, then cut again and again where findDelimiterPos() says,
    each piece trimmed too. findDelimiterPos() does not return the first delimiter: it returns
    the first place of the last delimiter in " =, \\t" order that the rest holds at all, so a
    tab wins over every other delimiter wherever it is in the line, and a blank (with no tab)
    over every '=' or ','.
    "Model = a.tflite" gives ["Model", "a.tflite"], but "Model = a.tflite\\t;x" gives
    ["Model = a.tflite", ";x"]."""
    if "password" in line or "Token" in line:
        pos = line.find("=")
        if pos < 0:
            return [line.strip(_FW_BLANKS), line.strip(_FW_BLANKS)]
        return [line[:pos].strip(_FW_BLANKS), line[pos + 1:].strip(_FW_BLANKS)]
    trim = _FW_BLANKS + _FW_DELIMS
    rest = line.strip(trim)
    out = []
    while True:
        pos = -1
        for d in _FW_DELIMS:        # findDelimiterPos(): the last delimiter found wins
            at = rest.find(d)
            if at >= 0:
                pos = at
        if pos < 0:
            break
        out.append(rest[:pos].strip(trim))
        rest = rest[pos + 1:].strip(trim)
    out.append(rest)
    return out


def fw_config_lines(config_ini):
    """config.ini as the firmware's line reads see it, as str (latin-1), each with its '\\n' if
    it has one.

    ClassFlowControll::InitFlow() and ClassFlow::getNextLine() read with fgets(zw, 1024) and
    take std::string(zw): fgets() reads up to and including the next '\\n', but at most 1023
    bytes, so a longer line comes as several pieces, each read as a line of its own (a header
    after 1023 bytes of comment is a header); std::string(zw) then ends each piece at its first
    NUL ("[takeimage]\\x00x" is "[takeimage]"). A last line with no '\\n' is returned too
    (see config_flow_models() and fw_looping_headers() for what that costs)."""
    out = []
    pos = 0
    while pos < len(config_ini):
        end = config_ini.find(b"\n", pos, pos + 1023)
        end = min(pos + 1023, len(config_ini)) if end < 0 else end + 1
        out.append(config_ini[pos:end].partition(b"\0")[0].decode("latin-1"))
        pos = end
    return out


def config_flow_models(config_ini):
    """The Model values the firmware's flow would load from config.ini, as
    [(section, value, basename)], in file order.

    Read the way the flow reads it. ClassFlowControll::InitFlow() takes the file line by line
    (fw_config_lines(): split at '\\n' only, in pieces of at most 1023 bytes, each cut at its
    first NUL) and starts a section at a line that, trimmed, is "[Analog]" or
    "[Digits]" (any case); ClassFlowCNNGeneral::ReadParameter() then reads lines until one
    that, trimmed, starts with '[' or ";[" (ClassFlow::isNewParagraph()). A ";[Analog]" header
    makes no flow, so that section's lines are never read; neither are "[Digit]" or any other
    section's. Inside a section, ClassFlow::getNextLine() skips blank lines and lines starting
    with ';' or '#'; an indented comment is not skipped but its first token then starts with
    ';' or '#', so it is no Model line either. Each line is split like ZerlegeZeile()
    (fw_split_line()); when the first token is "Model" (any case) and a second token follows,
    that is the value (so "Model x", "Model=x" and "Model = x ;note" all give "x", while a tab
    after the value, as in "Model = x<tab>;note", makes the line no Model line). The last
    Model line of a section is the one used; a section given twice makes two flows.

    A flow section with no such Model line gives (section, None, None): its ReadParameter()
    still loads a model (getNetworkParameter()), from an empty name, and fails.

    The value goes through settings_fs_resolve_model(): its exact path under /sdcard, else
    /sdcard/ro/models/<basename>. This tool puts models only in models/, so the basename
    (after the last '/', compared in any case as FAT does) against models/ is the test,
    whatever folder the value names (/config/, /ro/models/, a subfolder, none).

    A header such as "[Digits] ;note" or "[DigitsOld]" makes no section here; the firmware
    loops on it at boot, and fw_looping_headers() finds it, like every other header the
    firmware loops on (such as "[takeimage]"), so that the card is refused.

    Two differences from the firmware, both harmless: a flow header as the very last line with
    no newline after it is ignored by the firmware (InitFlow() and getNextLine() stop at
    feof()), but read here as a section with no Model line, so at worst it gives a needless
    warning; and a line that is empty once cut at its NUL (it starts with NUL) ends InitFlow()
    when InitFlow() reads it itself, outside a flow, while here reading goes on, so at worst
    sections the firmware never reaches are checked too."""
    found = []
    section = None
    value = None

    def close():
        if section is not None:
            found.append((section, value, None if value is None else value.rpartition("/")[2]))

    for raw in fw_config_lines(config_ini):
        line = raw.strip(_FW_BLANKS)
        if line[:1] == "[" or line[:2] == ";[":
            close()
            up = _fw_upper(line)
            section = line if up in FLOW_MODEL_SECTIONS else None
            value = None
            continue
        if section is None or not line or line[0] in ";#":
            continue
        tokens = fw_split_line(line)
        if _fw_upper(tokens[0]) == "MODEL" and len(tokens) > 1:
            value = tokens[1]
    close()
    return found


# Every section ClassFlowControll::CreateClassFlow() (ClassFlowControll.cpp) turns into a flow,
# with how it matches the trimmed header and how that flow's ReadParameter() accepts it. Both
# trim the line the same way (Helper.cpp trim()). When CreateClassFlow() takes a header that
# the flow's ReadParameter() rejects, ReadParameter() returns false without reading a line, so
# InitFlow() hands the same line to CreateClassFlow() again, and again: the firmware loops for
# ever at boot.
#   (create_key, create_prefix, read_accepts, read_any_case, flow name, correct spelling)
# create_prefix: CreateClassFlow() compares only len(create_key) characters of the upper-cased
# line; otherwise the whole upper-cased line. read_any_case: ReadParameter() upper-cases the
# line before comparing it with read_accepts; otherwise it compares the line exactly.
#   header           CreateClassFlow()        ReadParameter()
#                    ClassFlowControll.cpp
#   [TakeImage]      :260 any case            ClassFlowTakeImage.cpp:143 exact case     LOOPS
#   [Alignment]      :265 any case            ClassFlowAlignment.cpp:75 exact case      LOOPS
#   [Analog]         :270 any case            ClassFlowCNNGeneral.cpp:315 any case
#   [Digits...]      :275 any case, only the  ClassFlowCNNGeneral.cpp:317 any case,
#                    first 7 chars "[DIGITS"  whole line "[DIGITS]" only               LOOPS
#   [MQTT]           :281 any case            ClassFlowMQTT.cpp:109 any case
#   [InfluxDB]       :287 any case            ClassFlowInfluxDB.cpp:81 any case
#   [InfluxDBv2]     :291 any case            ClassFlowInfluxDBv2.cpp:83 any case
#   [Webhook]        :297 any case            ClassFlowWebhook.cpp:89 any case
#   [PostProcessing] :302 any case            ClassFlowPostProcessing.cpp:816 exact     LOOPS
#   [AutoTimer]      :312 any case            ClassFlowControll.cpp:676 any case
#   [DataLogging]    :316 any case            ClassFlowControll.cpp:677 any case
#   [Debug]          :320 any case            ClassFlowControll.cpp:676 any case
#   [System]         :324 any case            ClassFlowControll.cpp:677 any case
#   [Syslog]         :328 any case            ClassFlowControll.cpp:674 any case
# ClassFlowCNNGeneral::ReadParameter() (ClassFlowCNNGeneral.cpp:315-317) also accepts ";[...]"
# and "[Digit]" forms, but CreateClassFlow() never hands it one (";[" never matches, and
# "[DIGIT]" is not "[DIGITS"-prefixed). [MQTT], [InfluxDB], [InfluxDBv2] and [Webhook] make a
# flow only when the build enables them (ENABLE_MQTT, ...); either way they never loop. A
# ";[...]" header never matches any CreateClassFlow() test, so it never loops.
FW_FLOW_HEADERS = (
    ("[TAKEIMAGE]", False, ("[TakeImage]",), False, "TakeImage", "[TakeImage]"),
    ("[ALIGNMENT]", False, ("[Alignment]",), False, "Alignment", "[Alignment]"),
    ("[ANALOG]", False, ("[ANALOG]", ";[ANALOG]", "[DIGIT]", ";[DIGIT]", "[DIGITS]",
                         ";[DIGITS]"), True, "Analog", "[Analog]"),
    ("[DIGITS", True, ("[ANALOG]", ";[ANALOG]", "[DIGIT]", ";[DIGIT]", "[DIGITS]",
                       ";[DIGITS]"), True, "Digits", "[Digits]"),
    ("[MQTT]", False, ("[MQTT]",), True, "MQTT", "[MQTT]"),
    ("[INFLUXDB]", False, ("[INFLUXDB]",), True, "InfluxDB", "[InfluxDB]"),
    ("[INFLUXDBV2]", False, ("[INFLUXDBV2]",), True, "InfluxDBv2", "[InfluxDBv2]"),
    ("[WEBHOOK]", False, ("[WEBHOOK]",), True, "Webhook", "[Webhook]"),
    ("[POSTPROCESSING]", False, ("[PostProcessing]",), False, "PostProcessing",
     "[PostProcessing]"),
    ("[AUTOTIMER]", False, ("[AUTOTIMER]", "[DEBUG]", "[SYSTEM]", "[DATALOGGING]", "[SYSLOG]"),
     True, "AutoTimer", "[AutoTimer]"),
    ("[DATALOGGING]", False, ("[AUTOTIMER]", "[DEBUG]", "[SYSTEM]", "[DATALOGGING]",
                              "[SYSLOG]"), True, "DataLogging", "[DataLogging]"),
    ("[DEBUG]", False, ("[AUTOTIMER]", "[DEBUG]", "[SYSTEM]", "[DATALOGGING]", "[SYSLOG]"),
     True, "Debug", "[Debug]"),
    ("[SYSTEM]", False, ("[AUTOTIMER]", "[DEBUG]", "[SYSTEM]", "[DATALOGGING]", "[SYSLOG]"),
     True, "System", "[System]"),
    ("[SYSLOG]", False, ("[AUTOTIMER]", "[DEBUG]", "[SYSTEM]", "[DATALOGGING]", "[SYSLOG]"),
     True, "Syslog", "[Syslog]"),
)


def fw_creates_flow(entry, up):
    """Whether CreateClassFlow() makes the flow of this FW_FLOW_HEADERS entry for a trimmed,
    upper-cased (_fw_upper()) line."""
    key, prefix = entry[0], entry[1]
    return up.startswith(key) if prefix else up == key


def _fw_looping_section(line):
    """The FW_FLOW_HEADERS entry whose flow CreateClassFlow() makes for this trimmed line but
    whose ReadParameter() rejects it (so the firmware loops), or None."""
    up = _fw_upper(line)
    for entry in FW_FLOW_HEADERS:
        accepts, any_case = entry[2], entry[3]
        if not fw_creates_flow(entry, up):
            continue
        # No two FW_FLOW_HEADERS entries may match the same line. CreateClassFlow() runs all
        # its tests one after another (separate ifs) and the last one that matches wins, while
        # this loop stops at the first entry that matches; the two agree only because every
        # line matches at most one entry. A new entry (or prefix) that overlaps another must
        # change this loop too; test_fw_flow_headers_disjoint checks it.
        if (up if any_case else line) in accepts:
            return None
        return entry
    return None


def fw_looping_headers(config_ini):
    """The headers in config.ini that make the firmware loop for ever at boot, trimmed, in file
    order.

    ClassFlowControll::InitFlow() hands each line to CreateClassFlow(); when that makes a flow,
    the flow's ReadParameter() gets the line, and when it rejects it, it returns false without
    reading a line, so InitFlow() hands the same line to CreateClassFlow() again, and again.
    FW_FLOW_HEADERS lists, from the source, how CreateClassFlow() and each ReadParameter()
    compare the header. Two kinds of header loop:
    - [TakeImage], [Alignment] and [PostProcessing] in any other case (such as "[takeimage]" or
      "[POSTPROCESSING]"): CreateClassFlow() upper-cases the line, but their ReadParameter()
      compares it exactly;
    - a line whose upper-cased form starts with "[DIGITS" but is not exactly "[DIGITS]" (such as
      "[Digits] ;note" or "[DigitsOld]"): CreateClassFlow() compares only those 7 characters,
      ClassFlowCNNGeneral::ReadParameter() the whole line.
    Every other section is compared in any case by both, so never loops. Every line that,
    trimmed, starts with '[' reaches CreateClassFlow() (a flow's ReadParameter() stops at it,
    and lines outside a flow are all tried), so any such line counts, in any section; ";[..."
    lines never make a flow. Lines are the pieces fw_config_lines() gives, as the firmware's
    fgets(zw, 1024) reads them, so "[takeimage]\\x00x" and a header after 1023 bytes of comment
    both count. Like config_flow_models(), a header on the very last line with no newline is
    counted although the firmware ignores it, and so is a header after a line that starts
    with NUL, where InitFlow() may already have stopped: refusing that card costs only a
    rename."""
    bad = []
    for raw in fw_config_lines(config_ini):
        line = raw.strip(_FW_BLANKS)
        if _fw_looping_section(line):
            bad.append(line)
    return bad


def looping_headers_error(config_ini):
    """The refusal message for fw_looping_headers(), or None when there are none. Each header
    names the flow the firmware makes for it and the spelling that section needs."""
    bad = fw_looping_headers(config_ini)
    if not bad:
        return None
    msgs = []
    for h in bad:
        name, spelling = _fw_looping_section(h)[4:]
        msgs.append("config.ini line '%s': the firmware makes a %s flow for it, rejects the "
                    "header and loops at boot; rename it to %s (or ;%s to turn the section "
                    "off)" % (h, name, spelling, spelling))
    return "; ".join(msgs)


def seed_config_error(seed_files):
    """looping_headers_error() of every config.ini-named file in seed_files [(rel, data)] (any
    case), joined in order, or None when none has one: a later clean file clears no earlier
    error. (FAT names ignore case, so a seed reaching the card holds at most one.)"""
    errors = [looping_headers_error(data) for rel, data in seed_files
              if rel.lower() == "config.ini"]
    return "; ".join(e for e in errors if e) or None


def seed_flash_estimate(seed_files, free=SETTINGS_FREE):
    """seed_files: [(path under config_seed/, bytes)]. Returns a SeedEstimate computed the way
    the firmware's plan_tree() does (code/components/jomjol_storage/settings_fs.cpp): each file
    rounded up to whole LFS_BLOCKs plus one block, each folder below config_seed/ two blocks,
    then SEED_RESERVE, against the free space of a freshly formatted settings partition.
    Models and wlan.ini copies are skipped, as the firmware skips them. A folder counts even
    when it holds only skipped files (plan_tree() counts every folder it walks into); a
    wlan-named folder is skipped with everything below it."""
    files = 0
    data_bytes = 0
    needed = 0
    dirs = set()
    for rel, data in seed_files:
        parts = rel.split("/")
        for i in range(1, len(parts)):
            if is_wlan_file(parts[i - 1]):
                break   # the firmware skips a wlan-named folder with its whole subtree
            dirs.add("/".join(parts[:i]))
        if any(is_wlan_file(p) for p in parts):
            continue    # the firmware skips these names
        if is_model_name(parts[-1]):
            continue
        files += 1
        data_bytes += len(data)
        needed += ceil_div(len(data), LFS_BLOCK) * LFS_BLOCK + SEED_FILE_OVERHEAD
    needed += len(dirs) * SEED_DIR_BYTES + SEED_RESERVE
    return SeedEstimate(files, len(dirs), data_bytes, needed, free)


def collect_ro_files(sd_card_dir, html_dir=None, config_dir=None, include_demo=True,
                     include_seed=True, old_card=None):
    """Returns ([(path on P1, bytes)], [warnings], wlan) where wlan is the bytes of a wlan.ini
    for partition 2 (or None).

    old_card: an OldCard (from --from-old-card); its seed files and models replace config_dir.
    wlan.ini never goes to config_seed/: it is placed at the top of partition 2 (/sdcard/wlan.ini
    on the device), where the firmware tries it, copies it into flash after a successful WiFi
    connection and then deletes it from the card (docs-fork/wifi-in-flash.md).
    """
    wlan = None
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
    if old_card is not None and config_dir:
        raise PrepError("give --config-dir or --from-old-card, not both")
    for src in (up_cfg, config_dir):
        if not src or not os.path.isdir(src):
            continue
        for n in sorted(os.listdir(src)):
            if is_model_name(n) and os.path.isfile(os.path.join(src, n)):
                with open(os.path.join(src, n), "rb") as f:
                    data = f.read()
                if n in models and models[n] != data:
                    warnings.append("model %s from %s replaces the sd-card/ copy" % (n, src))
                models[n] = data
    if old_card is not None:
        for n, data in sorted(old_card.models.items()):
            if n in models and models[n] != data:
                warnings.append("model %s from the old card replaces the sd-card/ copy" % n)
            models[n] = data
    for n in sorted(models):
        files.append(("models/" + n, models[n]))

    if include_seed and old_card is not None:
        wlan = old_card.wlan
        for rel, data in old_card.seed:
            files.append(("config_seed/" + rel, data))
    elif include_seed:
        seed_src = config_dir or up_cfg
        if config_dir and not os.path.isfile(os.path.join(config_dir, "config.ini")):
            raise PrepError("--config-dir %s has no config.ini" % config_dir)
        if os.path.isdir(seed_src):
            if config_dir:
                names = {n.lower(): n for n in os.listdir(config_dir)}
                wpath = os.path.join(config_dir, names.get("wlan.ini", "wlan.ini"))
                if "wlan.ini" in names and os.path.isfile(wpath):
                    with open(wpath, "rb") as f:
                        wlan = f.read()
            def seed_skip(p):
                rel = os.path.relpath(p, seed_src).replace(os.sep, "/")
                if is_wlan_file(rel):
                    return True
                if is_model_name(os.path.basename(p)):
                    if "/" in rel:
                        warnings.append("config/%s left out: models are only taken from the "
                                        "top of the config folder" % rel)
                    return True
                return False

            add_tree(seed_src, "config_seed", skip=seed_skip)

    for path, data in files:
        if path.lower() == "config_seed/config.ini":
            have = {n.lower() for n in models}
            for section, value, base in config_flow_models(data):
                if value is None:
                    warnings.append("config.ini %s has no Model line the firmware reads, so "
                                    "it would find no model for it" % section)
                elif base.lower() not in have:
                    warnings.append("config.ini %s Model %s: %s is not in models/, so the "
                                    "firmware would find no model for it"
                                    % (section, value, base or "(no file name)"))

    demo = os.path.join(sd_card_dir, "demo")
    if include_demo and os.path.isdir(demo):
        add_tree(demo, "demo")
    # Last guard for every source (html, demo, models, seed): nothing that the firmware treats
    # as a wlan.ini copy may land on the read-only partition 1.
    kept = []
    for path, data in files:
        if is_wlan_file(path):
            warnings.append("%s left out: wlan.ini copies (WiFi passwords) never go to the "
                            "read-only partition 1" % path)
        else:
            kept.append((path, data))
    return kept, warnings, wlan


# ---------------------------------------------------------------------------------------------
# --from-old-card: settings from a camera's existing single-partition card

OLD_FIXED = ("config.ini", "reference.jpg", "align.txt", "prevalue.ini")
OLD_FAT_TYPES = (0x01, 0x04, 0x06, 0x0B, 0x0C, 0x0E)


class OldCard:
    """What --from-old-card takes from an old card: seed files and models, nothing else.

    seed: [(path under config_seed/, bytes)]; models: {name: bytes}; skipped: [old path].
    """

    def __init__(self, source):
        self.source = source
        self.seed = []
        self.wlan = None      # top-level wlan.ini: goes to partition 2, never to config_seed/
        self.models = {}
        self.skipped = []

    def take(self, rel, data):
        """rel: path below the old card's config/ folder."""
        parts = rel.split("/")
        name = parts[-1]
        low = name.lower()
        if is_wlan_file(rel):
            # Never seeded: partition 1 is read only. Only the card's top-level wlan.ini (the
            # one the old firmware used) goes to partition 2, see read_old_card().
            self.skipped.append("config/" + rel + " (WiFi settings: only the top-level "
                                "wlan.ini is taken)")
        elif len(parts) == 1 and low in OLD_FIXED:
            self.seed.append((low, data))     # the firmware opens these by lower-case name
        elif len(parts) == 1 and fnmatch.fnmatch(low, "ref*.jpg"):
            self.seed.append((name, data))
        elif len(parts) == 1 and is_model_name(name):
            self.models[name] = data
        elif len(parts) > 1 and parts[0].lower() == "certs":
            if is_model_name(name):
                # Models are only taken from the top of config/; the firmware would not seed
                # this one either, so say so rather than copy it into config_seed/.
                self.skipped.append("config/" + rel + " (model outside config/)")
            else:
                self.seed.append(("certs/" + "/".join(parts[1:]), data))
        else:
            self.skipped.append("config/" + rel)

    def finish(self):
        if not any(rel == "config.ini" for rel, _ in self.seed):
            raise PrepError("--from-old-card %s: no config/config.ini found" % self.source)
        self.seed.sort()
        return self


def read_old_card(source):
    """Reads an old card's config/ folder and wlan.ini from a directory (the card's top
    folder, e.g. where it is mounted) or from a card image / device (opened read only)."""
    oc = OldCard(source)
    if os.path.isdir(source):
        names = {n.lower(): n for n in os.listdir(source)}
        if "config" not in names or not os.path.isdir(os.path.join(source, names["config"])):
            raise PrepError("--from-old-card %s has no config/ folder; give the old card's top "
                            "folder (for just a config folder use --config-dir)" % source)
        cfg = os.path.join(source, names["config"])
        for root, dirs, files in os.walk(cfg):
            dirs.sort()
            for n in sorted(files):
                full = os.path.join(root, n)
                with open(full, "rb") as f:
                    oc.take(os.path.relpath(full, cfg).replace(os.sep, "/"), f.read())
        if "wlan.ini" in names and os.path.isfile(os.path.join(source, names["wlan.ini"])):
            with open(os.path.join(source, names["wlan.ini"]), "rb") as f:
                oc.wlan = f.read()
        return oc.finish()
    try:
        f = open(source, "rb")
    except OSError as e:
        raise PrepError("--from-old-card %s: %s" % (source, e))
    with f:
        vol = _find_old_volume(f)
        if vol is None:
            raise PrepError("--from-old-card %s: no FAT volume with a config/ folder found"
                            % source)
        cfg = vol.lookup("/config")
        for path, e in vol.walk(cfg.first_cluster):
            if not e.is_dir:
                oc.take(path.lstrip("/"), vol.read_file(e))
        for e in vol.listdir(0):
            if not e.is_dir and e.name.lower() == "wlan.ini":
                oc.wlan = vol.read_file(e)
                break
    return oc.finish()


def _find_old_volume(f):
    """The first FAT volume (an MBR partition, else a "super floppy" at offset 0) that has a
    config/ directory, or None."""
    f.seek(0)
    sector = f.read(SECTOR)
    offsets = []
    try:
        _, parts = fatfs.parse_mbr(sector)
        offsets += [p["first_lba"] * SECTOR for p in parts
                    if p["type"] in OLD_FAT_TYPES and p["first_lba"]]
    except FatError:
        pass
    offsets.append(0)
    for off in offsets:
        try:
            vol = FatVolume(f, off)
            cfg = vol.lookup("/config")
        except (FatError, OSError, ValueError, struct.error):
            continue
        if cfg is not None and cfg.is_dir:
            return vol
    return None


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
        self.index_info = None
        self.seed = None            # SeedEstimate, or None without config_seed/
        self.seed_error = None      # set when the firmware would refuse the seed
        self.config_error = None    # set when the seed's config.ini would loop the firmware

    def refusal(self):
        """Why the plan must not be written, or None (see --allow-oversize-seed; a
        config_error has no override)."""
        errors = [e for e in (self.config_error, self.seed_error) if e]
        return "; ".join(errors) if errors else None

    def check_writable(self):
        """Raises PrepError when the plan must not be written (see refusal())."""
        refusal = self.refusal()
        if refusal:
            raise PrepError(refusal)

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
        if self.index_info:
            lines.append("    (%s)" % self.index_info)
        lines.append("  Image slots (partition 3, /sdcard/img/<kind>/DDD/NNNNNN.jpg):")
        for k in self.image_kinds:
            lines.append("    %-8s %7d x %-8s = %s" % (
                k.name, k.slots, fmt_size(k.slot_bytes), fmt_size(k.slots * k.slot_bytes)))
        if self.seed is None:
            lines.append("  Settings seed (partition 1, config_seed/): none")
        else:
            if self.seed.over:
                verdict = "OVER: the firmware would copy none of it"
            elif self.seed.near:
                verdict = "within %d%% of the limit" % round(SEED_NEAR_FRACTION * 100)
            else:
                verdict = "fits"
            lines.append("  Settings seed (partition 1, config_seed/ -> flash settings):")
            lines.append("    " + self.seed.describe())
            lines.append("    (%s)" % verdict)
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


def check_manifest(data, kinds, ext, where):
    """The firmware must read back exactly these kinds (cardfmt mirrors its parser and caps)."""
    try:
        entries = cardfmt.parse_manifest_file(data, ext)     # as storage_service.cpp reads it
    except cardfmt.ManifestError as e:
        raise PrepError("%s would be rejected by the firmware: %s" % (where, e))
    got = [(e.kind, e.dir, e.slots, e.slot_bytes, e.ext) for e in entries]
    want = [(k.name, k.dir, k.slots, k.slot_bytes, ext) for k in kinds]
    if got != want:
        raise PrepError("internal: %s reads back as %s, not %s" % (where, got, want))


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


def build_p2(sectors, first_lba, text_kinds, stamp, wlan=None):
    cb = fatfs.choose_cluster_bytes(32, sectors, 4096, ALIGN)
    geo = FatGeometry(32, sectors, cb, ALIGN, hidden_sectors=first_lba)
    b = FatBuilder(geo, "AIOTE_LOG", _vol_id(), stamp)
    b.pad_alignment(tail_align=ALIGN)
    b.add_file("log/manifest.txt", data="".join(k.manifest_line() for k in text_kinds).encode())
    if wlan is not None:
        # /sdcard/wlan.ini on the device: imported into flash after a successful connection,
        # then deleted from the card (partition 2 is writable, partition 1 is not)
        b.add_file("wlan.ini", data=wlan)
    for k in text_kinds:
        b.mkdir(k.dir)
    for k in text_kinds:
        for i in range(k.slots):
            # The first slot of each kind starts on a 4 MiB boundary; slot sizes are multiples
            # of 4 KiB, so every slot (and every 4 KiB write block) is 4 KiB aligned.
            b.add_file(k.slot_path(i), size=k.slot_bytes, align=ALIGN if i == 0 else 0)
    b.layout()
    return b


def build_p3(sectors, first_lba, image_kinds, reserve_bytes, stamp, zero_images=True):
    smallest = min(k.slot_bytes for k in image_kinds)
    pref = 16 * 1024
    while pref > smallest and pref > SECTOR:
        pref //= 2
    cb = fatfs.choose_cluster_bytes(32, sectors, pref, ALIGN)
    geo = FatGeometry(32, sectors, cb, ALIGN, hidden_sectors=first_lba)
    reserve = ceil_div(reserve_bytes, cb)
    # Alignment gaps: before the first slot of each kind, and after the last slot (tail pad).
    align_waste = (len(image_kinds) + 1) * ceil_div(ALIGN, cb)
    room = geo.clusters - align_waste - 64
    if reserve >= room:
        raise PrepError("--img-free-mib %d is more than partition 3 (%s) can keep free; it "
                        "must leave room for the image slots (at most about %d here)"
                        % (reserve_bytes // MIB, fmt_size(sectors * SECTOR),
                           max(0, room * cb // MIB - 1)))
    avail = room - reserve
    fixed = [k for k in image_kinds if k.percent is None]
    shared = [k for k in image_kinds if k.percent is not None]
    need_fixed = sum(k.slots * ceil_div(k.slot_bytes, cb) + _dir_clusters_for(k.slots, cb)
                     for k in fixed)
    if need_fixed > avail:
        raise PrepError("the fixed image slot counts (%s) need %s but partition 3 has %s after "
                        "keeping %d MiB free (--img-free-mib); use fewer slots"
                        % (", ".join("%s x%d" % (k.name, k.slots) for k in fixed),
                           fmt_size(need_fixed * cb), fmt_size(avail * cb),
                           reserve_bytes // MIB))
    avail -= need_fixed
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
            raise PrepError("partition 3 (%s) has no room for one slot of each image kind "
                            "after keeping %d MiB free (--img-free-mib)"
                            % (fmt_size(sectors * SECTOR), reserve_bytes // MIB))
        b = FatBuilder(geo, "AIOTE_IMG", _vol_id(), stamp)
        b.pad_alignment(tail_align=ALIGN)
        b.add_file("manifest.txt",
                   data="".join(k.manifest_line() for k in image_kinds).encode())
        b.mkdir("tmp")
        for k in image_kinds:
            for d in range(ceil_div(k.slots, FILES_PER_DIR)):
                b.mkdir("%s/%03d" % (k.dir, d))
        for k in image_kinds:
            for i in range(k.slots):
                b.add_file(k.slot_path(i), size=k.slot_bytes, align=ALIGN if i == 0 else 0,
                           zero=zero_images)
        try:
            b.layout()
        except FatError:
            scale *= 0.995
            continue
        if b.free_clusters >= reserve:
            return b
        scale *= 0.995
    raise PrepError("could not fit the image slots into partition 3")


def images_per_round(kind, rois_per_round):
    return rois_per_round if kind.name == "roi" else 1


def size_index(image_kinds, round_minutes=DEFAULT_ROUND_MINUTES,
               min_round_minutes=DEFAULT_MIN_ROUND_MINUTES,
               rois_per_round=DEFAULT_ROIS_PER_ROUND):
    """(slots, slot_bytes, days the image slots hold) for the image index (images=auto).

    days: the most days any image kind's ring holds at round_minutes, with rois_per_round
    "roi" images and one image of every other kind per round. Slots: those days with
    INDEX_DAY_HEADROOM, plus today and tomorrow (cleared ahead), at least INDEX_MIN_SLOTS and at
    most the firmware's 400. Slot bytes: a day of index lines at min_round_minutes
    (INDEX_LINE_BYTES each) and the header sector, rounded up to INDEX_SLOT_STEP."""
    per_day = 1440.0 / round_minutes
    days = max(k.slots / (images_per_round(k, rois_per_round) * per_day) for k in image_kinds)
    slots = int(math.ceil(days * INDEX_DAY_HEADROOM)) + INDEX_SPARE_SLOTS
    slots = min(max(slots, INDEX_MIN_SLOTS), MAX_TEXT_SLOTS)
    lines = sum(images_per_round(k, rois_per_round) for k in image_kinds) * \
        int(math.ceil(1440.0 / min_round_minutes))
    slot_bytes = ceil_div(SECTOR + lines * INDEX_LINE_BYTES, INDEX_SLOT_STEP) * INDEX_SLOT_STEP
    return slots, min(slot_bytes, MAX_TEXT_BYTES), days


def _log_mib_for(text_kinds):
    """The smallest --log-mib that holds these text slots (with the file system and the 4 MiB
    alignment of each kind's first slot)."""
    need = sum(k.slots * k.slot_bytes for k in text_kinds)
    return ceil_div(need + 8 * MIB + len(text_kinds) * ALIGN, ALIGN) * 4


def plan_card(card_bytes, sd_card_dir, html_dir=None, config_dir=None, ro_mib=64, log_mib=None,
              text_specs=None, image_specs=None, img_free_mib=32, include_demo=True,
              include_seed=True, stamp=None, old_card=None, zero_images=True,
              round_minutes=DEFAULT_ROUND_MINUTES, min_round_minutes=DEFAULT_MIN_ROUND_MINUTES,
              rois_per_round=DEFAULT_ROIS_PER_ROUND, allow_oversize_seed=False):
    """log_mib None: DEFAULT_LOG_MIB, or more when an automatically sized image index
    (images=auto, the default) needs it.

    A config_seed/ that the firmware would refuse (seed_flash_estimate) sets plan.seed_error,
    and write_card() then refuses the plan, unless allow_oversize_seed (it becomes a warning).
    A config_seed/config.ini with a header that loops the firmware at boot
    (fw_looping_headers()) sets plan.config_error (every such file's errors, joined), which
    write_card() always refuses."""
    stamp = time.time() if stamp is None else stamp
    card_bytes -= card_bytes % SECTOR
    text_kinds = [parse_text_kind(s) for s in (text_specs or DEFAULT_TEXT)]
    image_kinds = [parse_image_kind(s) for s in (image_specs or DEFAULT_IMAGE)]
    for kinds, what in ((text_kinds, "text"), (image_kinds, "image")):
        names = [k.name for k in kinds]
        if len(set(names)) != len(names):
            raise PrepError("duplicate %s kind names" % what)
    for kinds, what in ((text_kinds, "--text"), (image_kinds, "--image")):
        if len(kinds) > cardfmt.MAX_KINDS:
            raise PrepError("at most %d %s kinds (the firmware reads no more)"
                            % (cardfmt.MAX_KINDS, what))
    text_names = [k.name for k in text_kinds]
    if image_kinds and cardfmt.INDEX_KIND not in text_names:
        raise PrepError("--text needs an '%s' kind (the image index): without it the firmware "
                        "saves no images; add e.g. --text %s=auto"
                        % (cardfmt.INDEX_KIND, cardfmt.INDEX_KIND))
    if not 0 < min_round_minutes <= round_minutes:
        raise PrepError("--min-round-minutes must be above 0 and at most --round-minutes")
    if not 1 <= rois_per_round <= 1000:
        raise PrepError("--rois-per-round must be 1..1000")
    auto_index = [k for k in text_kinds if k.auto]
    auto_log = log_mib is None
    if auto_log:
        log_mib = DEFAULT_LOG_MIB

    for name, val in (("--ro-mib", ro_mib), ("--log-mib", log_mib)):
        if val <= 0 or val % 4:
            raise PrepError("%s must be a positive multiple of 4, not %d" % (name, val))
    if img_free_mib < 0:
        raise PrepError("--img-free-mib must not be negative")
    warnings = []
    p1_size = ro_mib * MIB
    p2_start = P1_START + p1_size
    # Partition 3 is sized first (its image slots size an automatic index), then partition 2.
    # With log_mib not given, partition 2 then takes the size the index needs (at least
    # DEFAULT_LOG_MIB) and both are sized again, until that size holds; a bigger partition 2
    # makes partition 3, and so the index, smaller, so this settles in two or three rounds.
    for attempt in range(8):
        p2_size = log_mib * MIB
        p3_start = p2_start + p2_size
        p3_size = (card_bytes - p3_start) // ALIGN * ALIGN
        if p3_size < 64 * MIB:
            max_log = (card_bytes - P1_START - p1_size - 64 * MIB) // ALIGN * 4
            if max_log >= 4:
                hint = "the largest --log-mib that fits with --ro-mib %d is %d" % (ro_mib,
                                                                                  max_log)
            else:
                hint = "--ro-mib %d alone leaves no room; use a smaller --ro-mib or a bigger " \
                    "card" % ro_mib
            raise PrepError("card of %s is too small for --ro-mib %d and --log-mib %d: "
                            "partition 3 would be %s and needs at least 64 MiB (%s)"
                            % (fmt_size(card_bytes), ro_mib, log_mib,
                               fmt_size(max(p3_size, 0)), hint))
        fixed_text = [k for k in text_kinds if not k.auto]
        if sum(k.slots * k.slot_bytes for k in fixed_text) + 8 * MIB > p2_size:
            raise PrepError("the text slots need %s (plus a few MiB for the file system) but "
                            "--log-mib %d gives %s; use --log-mib %d or more, or fewer/smaller "
                            "--text slots"
                            % (fmt_size(sum(k.slots * k.slot_bytes for k in fixed_text)),
                               log_mib, fmt_size(p2_size), _log_mib_for(fixed_text)))
        b3 = build_p3(p3_size // SECTOR, p3_start // SECTOR, image_kinds, img_free_mib * MIB,
                      stamp, zero_images)
        index_note = index_info = None
        for k in auto_index:
            k.slots, k.slot_bytes, days = size_index(image_kinds, round_minutes,
                                                     min_round_minutes, rois_per_round)
            index_info = ("image index (images=auto): the image slots hold about %.0f days at "
                          "one round every %g min (%d roi images and 1 of each other kind per "
                          "round); a slot holds a day of index lines at one round every %g min"
                          % (days, round_minutes, rois_per_round, min_round_minutes))
            if not auto_log:
                # Fit the index into the given partition 2.
                room = p2_size - 8 * MIB - len(text_kinds) * ALIGN - \
                    sum(x.slots * x.slot_bytes for x in fixed_text)
                fit = max(0, room // k.slot_bytes)
                if fit < INDEX_MIN_SLOTS:
                    raise PrepError("--log-mib %d leaves room for %d image index slots of %s, "
                                    "fewer than %d; use --log-mib %d or more"
                                    % (log_mib, fit, fmt_size(k.slot_bytes), INDEX_MIN_SLOTS,
                                       _log_mib_for(text_kinds)))
                if fit < k.slots:
                    index_note = ("--log-mib %d holds %d days of the image index, but the "
                                  "image slots hold about %.0f days (at one round every %g "
                                  "min): older images stay on the card but cannot be found; "
                                  "use --log-mib %d"
                                  % (log_mib, fit - INDEX_SPARE_SLOTS, days, round_minutes,
                                     _log_mib_for(text_kinds)))
                    k.slots = int(fit)
            elif k.slots >= MAX_TEXT_SLOTS and \
                    days * INDEX_DAY_HEADROOM + INDEX_SPARE_SLOTS > MAX_TEXT_SLOTS:
                index_note = ("the image index keeps at most %d days (the firmware's limit), "
                              "but the image slots hold about %.0f days (at one round every "
                              "%g min): older images stay on the card but cannot be found"
                              % (MAX_TEXT_SLOTS - INDEX_SPARE_SLOTS, days, round_minutes))
        if auto_log and auto_index:
            target = max(DEFAULT_LOG_MIB, _log_mib_for(text_kinds))
            # Grow while the index does not fit; shrink to the size it needs only in the
            # first rounds, so this always ends.
            if target > log_mib or (target < log_mib and attempt < 3):
                log_mib = target
                continue
        break
    text_need = sum(k.slots * k.slot_bytes for k in text_kinds)
    if text_need + 8 * MIB > p2_size:
        raise PrepError("the text slots need %s (plus a few MiB for the file system) but "
                        "--log-mib %d gives %s; use --log-mib %d or more, or fewer/smaller "
                        "--text slots" % (fmt_size(text_need), log_mib, fmt_size(p2_size),
                                          _log_mib_for(text_kinds)))
    if index_note:
        warnings.append(index_note)
    for want in ("message", "data"):
        if want not in text_names:
            warnings.append("no '%s' text kind: the firmware's %s log is not kept on the card"
                            % (want, want))

    files, w, wlan = collect_ro_files(sd_card_dir, html_dir, config_dir, include_demo,
                                      include_seed, old_card)
    warnings += w
    prepared = ("created=%s\ntool=tools/sdcard/prepare_sdcard.py\ncard_bytes=%d\n"
                % (time.strftime("%Y-%m-%dT%H:%M:%S%z", time.localtime(stamp)), card_bytes))
    try:
        b1 = build_p1(p1_size // SECTOR, P1_START // SECTOR, files, stamp, prepared.encode())
    except FatError as e:
        raise PrepError("partition 1 (%s): %s; try a bigger --ro-mib" % (fmt_size(p1_size), e))
    try:
        b2 = build_p2(p2_size // SECTOR, p2_start // SECTOR, text_kinds, stamp, wlan)
    except FatError as e:
        raise PrepError("partition 2 (%s): %s; try a bigger --log-mib or fewer text slots"
                        % (fmt_size(p2_size), e))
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
    for kinds, ext, where in ((text_kinds, "txt", "log/manifest.txt"),
                              (image_kinds, "jpg", "manifest.txt")):
        check_manifest("".join(k.manifest_line() for k in kinds).encode(), kinds, ext, where)
    plan = CardPlan(card_bytes, parts, text_kinds, image_kinds, warnings, _vol_id())
    plan.index_info = index_info
    seed_files = [(p[len("config_seed/"):], d) for p, d in files if p.startswith("config_seed/")]
    if include_seed:
        plan.config_error = seed_config_error(seed_files)
    if include_seed and seed_files:
        plan.seed = seed_flash_estimate(seed_files)
        if plan.seed.over:
            msg = ("config_seed/ is too big for the firmware: it needs about %s of the settings "
                   "flash, more than the %s %s, so the firmware would copy none of it and run "
                   "unconfigured. Drop old reference images (e.g. *_org.jpg) or other spare "
                   "files from the seed (with --from-old-card, copy the old config/ to a folder, "
                   "trim it, and use --config-dir instead)"
                   % (fmt_size(plan.seed.needed), fmt_size(plan.seed.free), FREE_NOTE))
            if allow_oversize_seed:
                warnings.append(msg + " (written anyway: --allow-oversize-seed)")
            else:
                plan.seed_error = msg + ", or add --allow-oversize-seed to write it anyway"
        elif plan.seed.near:
            warnings.append("config_seed/ needs about %s of the %s %s: within %d%% of the "
                            "limit; later settings changes have little room"
                            % (fmt_size(plan.seed.needed), fmt_size(plan.seed.free), FREE_NOTE,
                               round(SEED_NEAR_FRACTION * 100)))
    return plan


# ---------------------------------------------------------------------------------------------
# Targets

def pwrite_all(fd, data, off):
    """os.pwrite until every byte is written (a write may be short); raises OSError if a write
    makes no progress."""
    view = memoryview(data)
    while len(view):
        n = os.pwrite(fd, view, off)
        if n <= 0:
            raise OSError(errno.EIO, "write at offset %d made no progress (%d bytes left)"
                          % (off, len(view)))
        view = view[n:]
        off += n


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

    def begin(self, total):
        pass

    def write(self, off, data):
        if off + len(data) > self.size:
            raise PrepError("internal: write beyond the end of the image")
        pwrite_all(self.fd, data, off)

    def zero(self, off, length):
        pass  # freshly truncated file: already reads as zero

    def sync(self, label=None):
        os.fsync(self.fd)

    def close(self):
        os.fsync(self.fd)
        os.close(self.fd)


BLKRRPART = 0x125F      # re-read the partition table
BLKFLSBUF = 0x1261      # flush and drop the device's buffer cache


class DeviceTarget:
    """A real card (or, for testing, an existing regular file): every zero range is written.

    Writes go through the page cache; the target syncs every SYNC_EVERY bytes so the progress
    shown is what has reached the card, and before verifying it drops the cache (BLKFLSBUF on a
    block device, posix_fadvise DONTNEED on a file) so the check reads the card itself.
    """

    CHUNK = 4 * MIB
    SYNC_EVERY = 64 * MIB

    def __init__(self, path, allow_large=False, allow_fixed=False, quiet=False,
                 sys_root="/sys", mounts="/proc/mounts", allow_file=False):
        st = os.stat(path)
        self.path = path
        self.quiet = quiet
        self.is_block = stat.S_ISBLK(st.st_mode)
        if not self.is_block and not stat.S_ISREG(st.st_mode):
            raise PrepError("%s is neither a block device nor a regular file" % path)
        if not self.is_block and not allow_file:
            raise PrepError("%s is an ordinary file, not a card device: --device would overwrite "
                            "it in place; add --force if that is really meant (to make a new "
                            "image file, give it as IMAGE instead of --device)" % path)
        if self.is_block:
            check_device_safe(path, allow_fixed, sys_root, mounts)
        flags = os.O_RDWR | (os.O_EXCL if self.is_block else 0)
        try:
            self.fd = os.open(path, flags)
        except OSError as e:
            raise PrepError("cannot open %s for writing: %s (mounted or in use?)" % (path, e))
        try:
            self.size = os.lseek(self.fd, 0, os.SEEK_END)
        except OSError:
            os.close(self.fd)
            raise
        if self.size > 64 * 1024 ** 3 and not allow_large:
            os.close(self.fd)
            raise PrepError("%s is %s; refusing a device over 64 GiB without --allow-large"
                            % (path, fmt_size(self.size)))
        self.total = 0
        self.done = 0
        self.unsynced = 0
        self._last_pct = -1
        self.ioctl = None           # tests replace it; None: fcntl.ioctl
        self.warn = lambda msg: print("warning: " + msg, file=sys.stderr, flush=True)

    def read(self, off, n):
        return os.pread(self.fd, n, off)

    def begin(self, total):
        self.total = total

    def _wrote(self, n):
        self.done += n
        self.unsynced += n
        if self.unsynced >= self.SYNC_EVERY:
            os.fdatasync(self.fd)
            self.unsynced = 0
            self._progress()

    def write(self, off, data):
        pwrite_all(self.fd, data, off)
        self._wrote(len(data))

    def zero(self, off, length):
        buf = bytes(self.CHUNK)
        end = off + length
        while off < end:
            n = min(self.CHUNK, end - off)
            pwrite_all(self.fd, buf[:n] if n < self.CHUNK else buf, off)
            off += n
            self._wrote(n)

    def _progress(self):
        if self.quiet or not self.total:
            return
        pct = int(100 * min(self.done, self.total) / self.total)
        if pct != self._last_pct and (pct // 5 != self._last_pct // 5):
            self._last_pct = pct
            print("  written to the card %3d%% (%s of %s)"
                  % (pct, fmt_size(self.done), fmt_size(self.total)),
                  file=sys.stderr, flush=True)

    def sync(self, label=None):
        if label and not self.quiet:
            print(label, file=sys.stderr, flush=True)
        os.fsync(self.fd)
        self.unsynced = 0
        self._progress()

    def _do_ioctl(self, req):
        if self.ioctl is not None:
            return self.ioctl(self.fd, req)
        import fcntl
        return fcntl.ioctl(self.fd, req)

    def close(self):
        """Flush to the card, drop cached copies of its blocks, re-read its partition table."""
        try:
            self.sync()
            dropped = False
            if self.is_block:
                try:
                    self._do_ioctl(BLKFLSBUF)
                    dropped = True
                except OSError as e:
                    self.warn("could not drop the cache of %s (BLKFLSBUF: %s); the check "
                              "below may read cached data" % (self.path, e))
            if not dropped and hasattr(os, "posix_fadvise"):
                os.posix_fadvise(self.fd, 0, 0, os.POSIX_FADV_DONTNEED)
            if self.is_block:
                try:
                    self._do_ioctl(BLKRRPART)
                except OSError as e:
                    self.warn("the kernel did not re-read the partition table of %s (%s); run "
                              "'sudo partprobe %s' or unplug and replug the card"
                              % (self.path, e, self.path))
        finally:
            os.close(self.fd)


def _sys_read(path):
    try:
        with open(path, "rb") as f:
            return f.read().decode("utf-8", "replace").strip()
    except OSError:
        return None


def check_device_safe(path, allow_fixed, sys_root="/sys", mounts="/proc/mounts"):
    real = os.path.realpath(path)
    name = os.path.basename(real)
    with open(mounts) as f:
        for line in f:
            fields = line.split()
            if len(fields) < 2:
                continue
            src = fields[0]
            if not src.startswith("/"):
                continue
            rsrc = os.path.realpath(src)
            if rsrc == real or (rsrc.startswith(real) and
                                re.match(r"^p?\d+$", rsrc[len(real):])):
                raise PrepError("%s is mounted (%s); unmount it first" % (src, fields[1]))
    sysdir = os.path.join(sys_root, "class", "block", name)
    if os.path.exists(os.path.join(sysdir, "partition")):
        raise PrepError("%s is a partition; give the whole card, e.g. /dev/sdX or /dev/mmcblkN"
                        % path)
    if allow_fixed:
        return
    if _sys_read(os.path.join(sysdir, "removable")) == "1":
        return
    if name.startswith("mmcblk"):
        mtype = _sys_read(os.path.join(sysdir, "device", "type"))
        if mtype == "SD":
            return
        raise PrepError("%s is an MMC device of type %r, not an SD card (built-in eMMC?); "
                        "use --allow-fixed if sure" % (path, mtype))
    raise PrepError("%s does not look like a removable card; use --allow-fixed if sure"
                    % path)


def device_identity(path, sys_root="/sys"):
    """[(what, value)] about a block device from sysfs: size, vendor, model, serial, ..."""
    name = os.path.basename(os.path.realpath(path))
    sysdir = os.path.join(sys_root, "class", "block", name)
    out = []
    sectors = _sys_read(os.path.join(sysdir, "size"))
    if sectors and sectors.isdigit():
        out.append(("size", "%d bytes (%s)" % (int(sectors) * 512, fmt_size(int(sectors) * 512))))
    dev = os.path.join(sysdir, "device")
    for what, fn in (("vendor", "vendor"), ("model", "model"), ("type", "type"),
                     ("name", "name"), ("manfid", "manfid"), ("oemid", "oemid"),
                     ("date", "date")):
        v = _sys_read(os.path.join(dev, fn))
        if v:
            out.append((what, v))
    serial = _sys_read(os.path.join(dev, "serial"))
    if not serial:
        # USB card readers: the serial number sits on the USB device a few levels up.
        d = os.path.realpath(dev) if os.path.exists(dev) else None
        for _ in range(8):
            if not d or d == os.path.dirname(d):
                break
            d = os.path.dirname(d)
            serial = _sys_read(os.path.join(d, "serial"))
            if serial:
                prod = _sys_read(os.path.join(d, "product"))
                if prod:
                    out.append(("usb product", prod))
                break
    if serial:
        out.append(("serial", serial))
    rem = _sys_read(os.path.join(sysdir, "removable"))
    if rem is not None:
        out.append(("removable", "yes" if rem == "1" else "no"))
    parts = []
    if os.path.isdir(sysdir):
        for n in sorted(os.listdir(sysdir)):
            if n.startswith(name) and os.path.exists(os.path.join(sysdir, n, "partition")):
                sz = _sys_read(os.path.join(sysdir, n, "size"))
                parts.append("%s %s" % (n, fmt_size(int(sz) * 512) if sz and sz.isdigit()
                                        else "?"))
    if parts:
        out.append(("partitions", ", ".join(parts)))
    return out


def existing_layout(read):
    """Describe what is on a card now, read with read(offset, n): MBR or GPT partitions and the
    FAT volume labels. Never raises."""
    class _F:
        def __init__(self):
            self.pos = 0

        def seek(self, p, whence=0):
            self.pos = p

        def read(self, n):
            data = read(self.pos, n)
            self.pos += len(data)
            return data

    out = []
    try:
        sector = read(0, SECTOR)
        _, parts = fatfs.parse_mbr(sector)
    except (FatError, OSError) as e:
        return ["no partition table (%s)" % e]
    if any(p["type"] == 0xEE for p in parts):
        return _gpt_layout(read) or ["GPT (unreadable)"]
    for p in parts:
        desc = "partition %d: type 0x%02X, %s at %s" % (
            p["index"], p["type"], fmt_size(p["sector_count"] * SECTOR),
            fmt_size(p["first_lba"] * SECTOR))
        try:
            v = FatVolume(_F(), p["first_lba"] * SECTOR)
            desc += ", FAT%d label %r" % (v.fat_type, v.label)
        except (FatError, OSError, ValueError, struct.error):
            desc += ", no FAT file system"
        out.append(desc)
    return out or ["MBR with no partitions"]


def _gpt_layout(read):
    try:
        hdr = read(SECTOR, SECTOR)
        if hdr[:8] != b"EFI PART":
            return None
        ent_lba, count, ent_size = struct.unpack_from("<QII", hdr, 72)
        count = min(count, 128)
        raw = read(ent_lba * SECTOR, count * ent_size)
        out = []
        for i in range(count):
            e = raw[i * ent_size:(i + 1) * ent_size]
            if len(e) < 128 or e[:16] == bytes(16):
                continue
            first, last = struct.unpack_from("<QQ", e, 32)
            label = e[56:128].decode("utf-16-le", "replace").split("\x00", 1)[0]
            out.append("GPT partition %d: %s, name %r" % (
                i + 1, fmt_size((last - first + 1) * SECTOR), label))
        return out or ["GPT with no partitions"]
    except (OSError, struct.error):
        return None


def confirm_device(target, expect_size=None, identity=(), stdin=None, out=None):
    """Show what is about to be erased and get the user's confirmation: on a terminal they type
    the device name; otherwise --expect-size must be given (and must match either way)."""
    stdin = sys.stdin if stdin is None else stdin
    out = sys.stderr if out is None else out
    real = os.path.realpath(target.path)
    print("About to ERASE %s%s:" % (target.path, "" if real == target.path else " (%s)" % real),
          file=out)
    print("  %-12s %d bytes (%s)" % ("size", target.size, fmt_size(target.size)), file=out)
    for what, val in identity:
        if what != "size":
            print("  %-12s %s" % (what, val), file=out)
    for line in existing_layout(target.read):
        print("  now: " + line, file=out)
    out.flush()
    if expect_size is not None and expect_size != target.size:
        raise PrepError("--expect-size %d does not match %s, which is %d bytes; wrong device?"
                        % (expect_size, target.path, target.size))
    try:
        tty = stdin.isatty()
    except (AttributeError, ValueError):
        tty = False
    if not tty:
        if expect_size is None:
            raise PrepError("not run from a terminal, so the device name cannot be typed: add "
                            "--expect-size BYTES with the card's exact size "
                            "(sudo blockdev --getsize64 %s)" % target.path)
        return
    names = {target.path, real, os.path.basename(real), os.path.basename(target.path)}
    print("Type the device name (%s) to erase it, anything else to stop: "
          % os.path.basename(real), end="", file=out, flush=True)
    answer = stdin.readline().strip()
    if answer not in names:
        raise PrepError("not confirmed; nothing was written")


def write_card(plan, target):
    """Write order, so an interrupted run never leaves a card that looks prepared:
    LBA 0 zeroed (old MBR gone), zero ranges, FATs/directories/file contents, boot sectors,
    sync, and the new MBR last."""
    plan.check_writable()
    card = plan.card_bytes
    zeros = [(SECTOR, P1_START - SECTOR)]           # old partition tables, GPT header
    if card > 2 * MIB:
        tail = card - MIB                              # backup GPT lives in the last sectors
        last_end = plan.parts[-1].offset + plan.parts[-1].size
        zeros.append((max(tail, last_end), card - max(tail, last_end)))
    meta, boot = [], []
    for p in plan.parts:
        w, z = p.builder.render()
        reserved_end = p.builder.geo.fat_start * SECTOR
        for off, data in w:
            (boot if off < reserved_end else meta).append((p.offset + off, data))
        zeros += [(p.offset + off, ln) for off, ln in z]
    zeros = [(off, ln) for off, ln in zeros if ln > 0]
    target.begin(SECTOR + sum(ln for _, ln in zeros) + sum(len(d) for _, d in meta + boot) +
                 SECTOR)
    target.write(0, bytes(SECTOR))
    target.sync()
    for off, ln in zeros:
        target.zero(off, ln)
    for off, data in meta:
        target.write(off, data)
    for off, data in boot:
        target.write(off, data)
    target.sync("  flushing to the card... (can take a while)")
    target.write(0, plan.mbr())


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
                    help="allow a device not reported as removable (or an MMC device that is "
                         "not an SD card)")
    ap.add_argument("--expect-size", type=int, metavar="BYTES",
                    help="the card's exact size in bytes (blockdev --getsize64); must match. "
                         "Needed with --device when not run from a terminal, where the device "
                         "name cannot be typed to confirm")
    zg = ap.add_mutually_exclusive_group()
    zg.add_argument("--zero-images", dest="zero_images", action="store_const", const=True,
                    help="write zeros over every image slot (on a card: nearly the whole card)")
    zg.add_argument("--no-zero-images", dest="zero_images", action="store_const", const=False,
                    help="leave old data in the image slots (default with --device; readers "
                         "use only the index length)")
    ap.add_argument("--force", action="store_true",
                    help="replace an existing image file; with --device, allow a target that "
                         "is an ordinary file rather than a block device")
    ap.add_argument("--plan-only", action="store_true", help="print the layout, write nothing")
    ap.add_argument("--sd-card-dir", default=default_sd,
                    help="the repo's sd-card/ folder (default %(default)s)")
    ap.add_argument("--html-dir", help="web pages (default <sd-card-dir>/html)")
    ap.add_argument("--config-dir",
                    help="a camera's config folder (config.ini, ref*.jpg, certs/); copied to "
                         "config_seed/ on partition 1, its *.tflite and *.tfl to models/. "
                         "Default: <sd-card-dir>/config")
    ap.add_argument("--from-old-card", metavar="IMAGE_OR_DIR",
                    help="take the settings from a camera's existing (single partition) card: "
                         "an image of it, or its top folder. Copies config/config.ini, ref*.jpg, "
                         "reference.jpg, align.txt, prevalue.ini, certs/ and the top-level "
                         "wlan.ini to the top of partition 2 (imported into flash by the firmware "
                         "after a successful WiFi connection, then deleted from the card), "
                         "config/*.tflite and *.tfl to models/; nothing else")
    ap.add_argument("--no-seed", action="store_true", help="no config_seed/ on partition 1")
    ap.add_argument("--allow-oversize-seed", action="store_true",
                    help="write a config_seed/ that is over what the firmware copies into its "
                         "448 KiB settings partition (it then copies none of it and runs "
                         "unconfigured until config.ini is uploaded)")
    ap.add_argument("--no-demo", action="store_true", help="leave out demo/")
    ap.add_argument("--ro-mib", type=int, default=64, help="partition 1 size (default 64)")
    ap.add_argument("--log-mib", type=int,
                    help="partition 2 size (default %d, or more when the automatically sized "
                         "image index needs it)" % DEFAULT_LOG_MIB)
    ap.add_argument("--text", action="append", metavar="KIND=COUNTxSIZE|images=auto",
                    help="text slot kind; repeat; replaces the defaults %s. images=auto sizes "
                         "the image index from the image slots" % " ".join(DEFAULT_TEXT))
    ap.add_argument("--round-minutes", type=float, default=DEFAULT_ROUND_MINUTES,
                    help="images=auto: expected minutes between rounds; the index keeps the "
                         "days the image slots hold at this rate (default %g)"
                         % DEFAULT_ROUND_MINUTES)
    ap.add_argument("--min-round-minutes", type=float, default=DEFAULT_MIN_ROUND_MINUTES,
                    help="images=auto: shortest minutes between rounds; an index slot holds a "
                         "day of lines at this rate (default %g)" % DEFAULT_MIN_ROUND_MINUTES)
    ap.add_argument("--rois-per-round", type=int, default=DEFAULT_ROIS_PER_ROUND,
                    help="images=auto: roi images saved per round (default %d); every other "
                         "image kind counts 1 per round" % DEFAULT_ROIS_PER_ROUND)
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
        if args.from_old_card and args.config_dir:
            raise PrepError("give --config-dir or --from-old-card, not both")
        if args.from_old_card and args.no_seed:
            raise PrepError("--from-old-card only fills config_seed/; it makes no sense with "
                            "--no-seed")
        old_card = read_old_card(args.from_old_card) if args.from_old_card else None
        if old_card is not None and not args.quiet:
            print("From the old card %s: config_seed/ gets %s; models/ gets %s; wlan.ini %s"
                  % (args.from_old_card, ", ".join(r for r, _ in old_card.seed),
                     ", ".join(sorted(old_card.models)) or "nothing",
                     "goes to partition 2" if old_card.wlan is not None else "not found"))
            if old_card.skipped:
                print("  not copied: %s" % ", ".join(old_card.skipped[:20]) +
                      (" and %d more" % (len(old_card.skipped) - 20)
                       if len(old_card.skipped) > 20 else ""))
        target = None
        if args.device:
            if not args.yes_really_erase and not args.plan_only:
                raise PrepError("--device erases the whole card; add --yes-really-erase")
            if args.size:
                raise PrepError("--size is taken from the device")
            if args.plan_only:
                fd = os.open(args.device, os.O_RDONLY)
                try:
                    card_bytes = os.lseek(fd, 0, os.SEEK_END)
                finally:
                    os.close(fd)
            else:
                # Every safety check on the device (mounted, partition, removable, size,
                # ordinary file) happens here; opening it writes nothing. The plan is made and
                # shown, and an oversize seed or a config.ini that loops the firmware refused,
                # before the user is asked to confirm.
                target = DeviceTarget(args.device, args.allow_large, args.allow_fixed,
                                      args.quiet, allow_file=args.force)
                card_bytes = target.size
        else:
            if not args.size:
                raise PrepError("--size is needed for an image file")
            if not args.output and not args.plan_only:
                raise PrepError("give an image file name (or --device)")
            card_bytes = fatfs.parse_size(args.size)

        zero_images = args.zero_images
        if zero_images is None:
            zero_images = target is None        # free in a sparse image, slow on a card
        try:
            plan = plan_card(card_bytes, args.sd_card_dir, args.html_dir, args.config_dir,
                             args.ro_mib, args.log_mib, args.text, image_specs,
                             args.img_free_mib, not args.no_demo, not args.no_seed,
                             old_card=old_card, zero_images=zero_images,
                             round_minutes=args.round_minutes,
                             min_round_minutes=args.min_round_minutes,
                             rois_per_round=args.rois_per_round,
                             allow_oversize_seed=args.allow_oversize_seed)
            for w in plan.warnings:
                print("warning: " + w, file=sys.stderr)
            if not args.quiet:
                print(plan.describe())
            sys.stdout.flush()
            refusal = plan.refusal()
            if refusal:
                raise PrepError(refusal + ("; the card would be refused" if args.plan_only
                                           else "; nothing was written"))
            if args.plan_only:
                return 0
            if target is not None:
                confirm_device(target, args.expect_size,
                               device_identity(args.device) if target.is_block else ())
        except BaseException:
            if target is not None:
                os.close(target.fd)         # nothing written yet
            raise
        on_device = target is not None
        if target is None:
            target = ImageTarget(args.output, plan.card_bytes, args.force)
        try:
            if on_device and not args.quiet:
                print("Image slots: %s" % ("zero filled (--zero-images)" if zero_images else
                                           "old data left in place (readers use the index "
                                           "length)"))
            t0 = time.time()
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
