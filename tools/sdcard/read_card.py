#!/usr/bin/env python3
"""Read back an AI-on-the-Edge card (image file or device, opened read only).

  read_card.py info    CARD           partitions, volumes and manifests
  read_card.py verify  CARD [--deep]  MBR, manifests, slot sizes and contiguity
  read_card.py extract CARD OUTDIR    text slots -> OUTDIR/logs/<kind>/<day>.txt,
                                      images (via the image index) -> OUTDIR/images/<kind>/
                                      (OUTDIR empty or new; --force clears an earlier extract)

Everything is read the way the firmware reads it (cardfmt.py mirrors its code): manifests with
the firmware's grammar and caps; a text slot up to the end the firmware's search finds, with
NUL bytes (holes left by card faults) skipped and an unfinished last line left out; images
from the newest valid index line of their slot, checked against the trailer the firmware writes
after each image (length, time, CRC-32), so an image whose index line was lost is skipped and
reported instead of being cut to the old length.
A slot whose FAT chain is damaged is read straight from its first cluster for the slot size
(slot files are contiguous by construction) and the damage is listed under problems.
"""

import argparse
import datetime
import os
import re
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import cardfmt  # noqa: E402
import fatfs  # noqa: E402
from fatfs import MIB, SECTOR, FatError, FatVolume, ceil_div, fmt_size  # noqa: E402

EXPECTED = {1: ("AIOTE_RO", 16, (0x04, 0x06, 0x0E)),
            2: ("AIOTE_LOG", 32, (0x0B, 0x0C)),
            3: ("AIOTE_IMG", 32, (0x0B, 0x0C))}
MANIFEST_PATH = {2: "/log/manifest.txt", 3: "/manifest.txt"}
DEFAULT_EXT = {2: "txt", 3: "jpg"}
# What the firmware does with a manifest it rejects (storage_service.cpp read_manifest()).
MANIFEST_REJECTED = {
    2: "the firmware rejects the whole log manifest: no text log of any kind is kept on the "
       "card (message, data, and the image index, so no images are saved either)",
    3: "the firmware rejects the whole image manifest: no images are saved",
}
HEADER_RE = re.compile(r"^# aiote slot day=(\d{4}-\d{2}-\d{2}) kind=(\S+)\s*$")
INDEX_KIND = cardfmt.INDEX_KIND
ALIGN_SECTORS = 4 * MIB // SECTOR
FILES_PER_DIR = 1000


class Kind:
    def __init__(self, name, dir, slots, slot_bytes, ext):
        self.name, self.dir, self.slots, self.slot_bytes, self.ext = \
            name, dir, slots, slot_bytes, ext

    def slot_path(self, i):
        if self.ext == "jpg":
            return "/%s/%03d/%06d.jpg" % (self.dir, i // FILES_PER_DIR, i)
        return "/%s/slot_%02d.txt" % (self.dir, i)


def parse_manifest(text, default_ext="txt"):
    """Manifest (bytes or str) -> [Kind], with the firmware's grammar and caps (cardfmt.py:
    manifest.cpp and storage_service.cpp). A line without ext= gets default_ext (txt on
    partition 2, jpg on partition 3) before the caps are checked, as the firmware does, so it
    gets that kind's caps. Raises FatError for anything the firmware rejects (it then uses no
    kind of that manifest)."""
    if isinstance(text, str):
        text = text.encode("utf-8")
    try:
        entries = cardfmt.parse_manifest_file(text, default_ext)
    except cardfmt.ManifestError as e:
        raise FatError("manifest %s" % e)
    return [Kind(e.kind, e.dir, e.slots, e.slot_bytes, e.ext) for e in entries]


class Card:
    """An opened card: MBR, the three volumes and their manifests (where readable)."""

    def __init__(self, path):
        self.path = path
        self.f = open(path, "rb")
        self.f.seek(0, os.SEEK_END)
        self.size = self.f.tell()
        self.f.seek(0)
        self.disk_id, self.parts = fatfs.parse_mbr(self.f.read(SECTOR))
        self.vols = {}
        self.vol_errors = {}
        for p in self.parts:
            try:
                self.vols[p["index"]] = FatVolume(self.f, p["first_lba"] * SECTOR,
                                                  p["sector_count"] * SECTOR)
            except FatError as e:
                self.vol_errors[p["index"]] = str(e)
        self.kinds = {}
        self.manifest_errors = {}
        for idx, mpath in MANIFEST_PATH.items():
            v = self.vols.get(idx)
            if v is None:
                continue
            try:
                self.kinds[idx] = parse_manifest(v.read_path(mpath), DEFAULT_EXT[idx])
            except FatError as e:
                self.manifest_errors[idx] = str(e)

    def close(self):
        self.f.close()

    def kind(self, idx, name):
        for k in self.kinds.get(idx, []):
            if k.name == name:
                return k
        return None

    def slot_entries(self, idx, kind):
        """{slot: DirEntry} for every slot file of a kind that exists (one listdir per dir)."""
        v = self.vols[idx]
        out = {}
        if kind.ext == "jpg":
            top = v.lookup("/" + kind.dir)
            if top is None or not top.is_dir:
                return out
            for d in v.listdir(top.first_cluster):
                if not d.is_dir:
                    continue
                for e in v.listdir(d.first_cluster):
                    m = re.match(r"^(\d{6})\.jpg$", e.name, re.I)
                    if m and not e.is_dir and d.name == "%03d" % (int(m.group(1)) // 1000):
                        out[int(m.group(1))] = e
        else:
            top = v.lookup("/" + kind.dir)
            if top is None or not top.is_dir:
                return out
            for e in v.listdir(top.first_cluster):
                m = re.match(r"^slot_(\d{2,3})\.txt$", e.name, re.I)
                if m and not e.is_dir and e.name.lower() == "slot_%02d.txt" % int(m.group(1)):
                    out[int(m.group(1))] = e
        return out

    def read_raw(self, idx, entry, nbytes):
        """nbytes straight from a file's first cluster, ignoring the FAT (for a slot file whose
        chain is damaged: slots are contiguous by construction). Stops at the volume end."""
        v = self.vols[idx]
        if not 2 <= entry.first_cluster < v.clusters + 2:
            raise FatError("first cluster %d is outside the volume" % entry.first_cluster)
        off = v.cluster_offset(entry.first_cluster)
        end = min(off + nbytes, v.cluster_offset(v.clusters + 2))
        self.f.seek(v.offset + off)
        return self.f.read(max(0, end - off))

    def slot_reader(self, idx, entry, slot_bytes=None, problems=None):
        """(read(offset, n), size) over a slot file. A contiguous file is read in place; a
        fragmented one through its FAT chain. If the chain is damaged and `problems` is a list,
        the problem is added there and the slot is read raw from its first cluster for
        slot_bytes (default: the size in its directory entry)."""
        v = self.vols[idx]
        try:
            off, _, contiguous = v.extent(entry)
        except FatError as e:
            if problems is None:
                raise
            problems.append("%s; read raw from its first cluster" % e)
            data = self.read_raw(idx, entry, slot_bytes or entry.size)
            return (lambda o, n: data[o:o + n]), len(data)
        if not contiguous:
            data = v.read_file(entry)
            return (lambda o, n: data[o:o + n]), len(data)
        size = entry.size

        def read(o, n):
            n = max(0, min(n, size - o))
            self.f.seek(v.offset + off + o)
            return self.f.read(n)
        return read, size

    def read_text_slot(self, entry, slot_bytes=None, problems=None, check_after=False):
        """A text slot as the firmware reads it: a cardfmt.TextView (text up to the end the
        firmware finds, NUL bytes skipped; holes, unfinished tail and data after the end
        reported separately)."""
        read, size = self.slot_reader(2, entry, slot_bytes, problems)
        return cardfmt.text_view(read, size, check_after)


# ---------------------------------------------------------------------------------------------
# verify

def verify_card(card, deep=False, notes=None):
    """Returns a list of problems (empty if the card is good). Adds remarks to `notes`."""
    probs = []
    notes = [] if notes is None else notes
    idxs = [p["index"] for p in card.parts]
    if idxs != [1, 2, 3]:
        probs.append("MBR: expected partitions 1, 2, 3, found %s" % idxs)
    prev_end = 1
    for p in card.parts:
        i = p["index"]
        if i not in EXPECTED:
            continue
        label, fat_type, types = EXPECTED[i]
        if p["type"] not in types:
            probs.append("partition %d: type 0x%02X, expected one of %s"
                         % (i, p["type"], ", ".join("0x%02X" % t for t in types)))
        if p["first_lba"] % ALIGN_SECTORS:
            probs.append("partition %d: start LBA %d is not on a 4 MiB boundary"
                         % (i, p["first_lba"]))
        if p["first_lba"] < prev_end:
            probs.append("partition %d overlaps the one before it" % i)
        prev_end = p["first_lba"] + p["sector_count"]
        if prev_end * SECTOR > card.size:
            probs.append("partition %d ends beyond the end of the card" % i)
        if i in card.vol_errors:
            probs.append("partition %d: no valid FAT volume: %s" % (i, card.vol_errors[i]))
            continue
        v = card.vols[i]
        if v.label != label:
            probs.append("partition %d: label %r, expected %r" % (i, v.label, label))
        if v.fat_type != fat_type:
            probs.append("partition %d: FAT%d, expected FAT%d" % (i, v.fat_type, fat_type))
        if v.hidden_sectors != p["first_lba"]:
            notes.append("partition %d: BPB hidden sectors %d != start LBA %d"
                         % (i, v.hidden_sectors, p["first_lba"]))
        fats = [v.fat_bytes(n) for n in range(v.num_fats)]
        if any(x != fats[0] for x in fats[1:]):
            probs.append("partition %d: the FAT copies differ" % i)
        fsi = v.fsinfo()
        if fsi is not None:
            free = v.free_count()
            if fsi[0] != free:
                notes.append("partition %d: FSInfo free count %d, FAT says %d"
                             % (i, fsi[0], free))
    for idx, err in card.manifest_errors.items():
        probs.append("partition %d: manifest: %s: %s" % (idx, err, MANIFEST_REJECTED[idx]))
    for idx in (2, 3):
        if idx in card.vols and idx not in card.kinds and idx not in card.manifest_errors:
            probs.append("partition %d: no manifest" % idx)
    if 2 in card.kinds:
        names = {k.name for k in card.kinds[2] if k.ext == "txt"}
        if card.kinds.get(3) and INDEX_KIND not in names:
            probs.append("partition 2: no '%s' text kind (the image index): the firmware "
                         "saves no images without it" % INDEX_KIND)
        for want in ("message", "data"):
            if want not in names:
                notes.append("partition 2: no '%s' text kind: the firmware's %s log is not "
                             "kept on the card" % (want, want))
    for idx, kinds in card.kinds.items():
        v = card.vols[idx]
        want_ext = DEFAULT_EXT[idx]
        used = bytearray(v.clusters + 2)
        pad = v.lookup("/" + fatfs.PAD_NAME)
        if pad is not None and not pad.is_dir and pad.first_cluster:
            try:
                for c in v.chain(pad.first_cluster, ceil_div(pad.size, v.cluster_bytes)):
                    used[c] = 1
            except FatError as err:
                probs.append("partition %d: %s: %s" % (idx, fatfs.PAD_NAME, err))
        for k in kinds:
            if k.ext != want_ext:
                probs.append("partition %d kind %s: ext=%s, expected %s"
                             % (idx, k.name, k.ext, want_ext))
                continue
            # The parser already refuses these (and then no kind is read at all); checked
            # again in case a Kind came from elsewhere.
            if idx == 2 and k.slots > cardfmt.MAX_TEXT_SLOTS:
                probs.append("partition 2 kind %s: %d slots, more than %d: %s"
                             % (k.name, k.slots, cardfmt.MAX_TEXT_SLOTS, MANIFEST_REJECTED[2]))
            if idx == 2 and not (cardfmt.MIN_TEXT_BYTES <= k.slot_bytes <=
                                 cardfmt.MAX_TEXT_BYTES):
                probs.append("partition 2 kind %s: slot size %d, outside %d..%d: %s"
                             % (k.name, k.slot_bytes, cardfmt.MIN_TEXT_BYTES,
                                cardfmt.MAX_TEXT_BYTES, MANIFEST_REJECTED[2]))
            if idx == 3 and not (cardfmt.MIN_IMAGE_BYTES <= k.slot_bytes <=
                                 cardfmt.MAX_IMAGE_BYTES):
                probs.append("partition 3 kind %s: slot size %d, outside %d..%d: %s"
                             % (k.name, k.slot_bytes, cardfmt.MIN_IMAGE_BYTES,
                                cardfmt.MAX_IMAGE_BYTES, MANIFEST_REJECTED[3]))
            entries = card.slot_entries(idx, k)
            extra = set(entries) - set(range(k.slots))
            if extra:
                notes.append("partition %d kind %s: %d files beyond the manifest's slot count"
                             % (idx, k.name, len(extra)))
            missing = sized = fragmented = shared = 0
            firsts = {}
            for s in range(k.slots):
                e = entries.get(s)
                if e is None:
                    missing += 1
                    if missing <= 3:
                        probs.append("%s: missing" % k.slot_path(s))
                    continue
                if e.size != k.slot_bytes:
                    sized += 1
                    if sized <= 3:
                        probs.append("%s: size %d, manifest says %d"
                                     % (k.slot_path(s), e.size, k.slot_bytes))
                try:
                    cl = v.file_clusters(e)
                except FatError as err:
                    probs.append("%s: %s" % (k.slot_path(s), err))
                    continue
                if len(cl) != ceil_div(e.size, v.cluster_bytes) or \
                        (cl and cl[-1] - cl[0] != len(cl) - 1) or \
                        any(cl[j + 1] != cl[j] + 1 for j in range(len(cl) - 1)):
                    fragmented += 1
                    if fragmented <= 3:
                        probs.append("%s: not one contiguous cluster run" % k.slot_path(s))
                if cl:
                    firsts[s] = cl[0]
                for c in cl:
                    if used[c]:
                        shared += 1
                    used[c] = 1
            if idx == 3:
                probs += slot_order_problems(k, firsts, ceil_div(k.slot_bytes, v.cluster_bytes))
            for count, what in ((missing, "missing"), (sized, "wrong size"),
                                (fragmented, "fragmented"), (shared, "shared clusters")):
                if count > 3:
                    probs.append("partition %d kind %s: %d slot files %s in total"
                                 % (idx, k.name, count, what))
            if deep and idx == 2:
                for s, e in sorted(entries.items()):
                    try:
                        tv = card.read_text_slot(e, check_after=True)
                    except FatError as err:
                        probs.append("%s: %s" % (k.slot_path(s), err))
                        continue
                    probs += ["%s: %s" % (k.slot_path(s), p) for p in text_problems(tv)]
                    notes += ["%s: %s" % (k.slot_path(s), n) for n in text_notes(tv)]
    return probs


def slot_order_problems(k, firsts, slot_clusters):
    """The firmware computes an image slot's sectors as first(0) + slot * stride (stride from
    slots 0 and 1, at least one slot long) once a probe of a few slots agrees, and checks the
    rest lazily; a card that breaks the rule still works, but every save then resolves its
    slot through FatFS. prepare_sdcard.py lays each kind's slots out back to back in slot
    order, so on its cards this always holds."""
    if 0 not in firsts or 1 not in firsts:
        return []
    stride = firsts[1] - firsts[0]
    if stride < slot_clusters:
        return ["partition 3 kind %s: slot 1 starts %d clusters after slot 0 (a slot is %d): "
                "slots are not back to back in slot order" % (k.name, stride, slot_clusters)]
    bad = [s for s in sorted(firsts) if firsts[s] != firsts[0] + s * stride]
    if not bad:
        return []
    return ["partition 3 kind %s: %d slot files are not back to back in slot order (first: %s; "
            "the firmware then resolves every slot through FatFS)"
            % (k.name, len(bad), k.slot_path(bad[0]))]


def text_problems(tv):
    """Problems in a text slot that the firmware does not tolerate: data beyond the end its
    search finds (a zero run longer than the search looks past, or old data never cleared)
    is never read and gets overwritten by later appends."""
    if tv.after is not None:
        return ["non-zero data at offset %d, after the end of the text the firmware finds "
                "(offset %d): the firmware never reads it" % (tv.after, tv.end)]
    return []


def text_notes(tv):
    """Things in a text slot that the firmware tolerates (holes, an unfinished last line)."""
    out = []
    if tv.holes:
        out.append("%d hole(s) of NUL bytes inside the text (%d bytes, first at offset %d), "
                   "skipped as the firmware does" % (len(tv.holes), sum(n for _, n in tv.holes),
                                                     tv.holes[0][0]))
    if tv.tail:
        out.append("unfinished last line (%d bytes after the last newline), not read by the "
                   "firmware" % len(tv.tail))
    return out


def verify_path(path, deep=False, quiet=False):
    try:
        card = Card(path)
    except (FatError, OSError) as e:
        return ["cannot read the card: %s" % e]
    notes = []
    try:
        probs = verify_card(card, deep, notes)
    finally:
        card.close()
    if not quiet:
        for n in notes:
            print("note: " + n)
    return probs


# ---------------------------------------------------------------------------------------------
# info

def info(card):
    lines = ["%s: %s, disk id %08X" % (card.path, fmt_size(card.size), card.disk_id)]
    for p in card.parts:
        i = p["index"]
        v = card.vols.get(i)
        desc = card.vol_errors.get(i, "")
        if v:
            fsi = v.fsinfo()
            free = fsi[0] if fsi else v.free_count()
            desc = "FAT%d %-9s cluster %-7s data at +%s, free %s" % (
                v.fat_type, v.label, fmt_size(v.cluster_bytes), fmt_size(v.data_start * SECTOR),
                fmt_size(free * v.cluster_bytes))
        lines.append("  %d  type 0x%02X  start %-9s size %-10s %s" % (
            i, p["type"], fmt_size(p["first_lba"] * SECTOR), fmt_size(p["sector_count"] * SECTOR),
            desc))
    for idx, kinds in sorted(card.kinds.items()):
        for k in kinds:
            lines.append("  p%d kind=%-8s dir=%-12s slots=%-7d bytes=%-8d (%s)" % (
                idx, k.name, k.dir, k.slots, k.slot_bytes, fmt_size(k.slots * k.slot_bytes)))
    if 1 in card.vols:
        try:
            lines.append("  p1 prepared.txt: " + " ".join(
                card.vols[1].read_path("/prepared.txt").decode().split()))
        except FatError:
            pass
    return "\n".join(lines)


# ---------------------------------------------------------------------------------------------
# extract

def _safe_name(name):
    name = os.path.basename(name.replace("\\", "/")).strip()
    name = re.sub(r"[^A-Za-z0-9._-]", "_", name) or "image"
    if not name.lower().endswith((".jpg", ".jpeg")):
        name += ".jpg"
    return name


def _utc(t):
    return datetime.datetime.fromtimestamp(t, datetime.timezone.utc)


EXTRACT_OUTPUTS = ("logs", "images", "summary.txt")   # what extract() writes in outdir


def prepare_outdir(outdir, force=False):
    """An empty (or new) output folder, so an extract never mixes with an earlier one (file
    names that exist already would get _slotNN / _sNNNNNN copies). A folder that is not empty
    is refused unless force; with force, the outputs of an earlier extract (logs/, images/,
    summary.txt) are deleted first and anything else in the folder is left alone."""
    if os.path.isdir(outdir) and os.listdir(outdir):
        if not force:
            raise FatError("output folder %s is not empty; give an empty or new folder, or "
                           "--force to delete its logs/, images/ and summary.txt first" % outdir)
        for n in EXTRACT_OUTPUTS:
            p = os.path.join(outdir, n)
            if os.path.isdir(p) and not os.path.islink(p):
                shutil.rmtree(p)
            elif os.path.lexists(p):
                os.unlink(p)
    os.makedirs(outdir, exist_ok=True)


def extract(card, outdir, since=None, want_text=True, want_images=True, force=False):
    """Returns the summary text. A damaged slot (or directory) is reported under problems and
    the rest is still extracted. Holes and unfinished lines are listed under notes. outdir must
    be empty or new (see prepare_outdir(); force clears an earlier extract's outputs)."""
    summary = []
    problems = []
    notes = []
    if 2 not in card.kinds:
        raise FatError("partition 2 has no readable manifest")
    prepare_outdir(outdir, force)
    # (day, slot, line number, kind, image slot, length, name, unix time). The newest line for
    # an image slot is the last one in slot-day order: the unix time is not used for ordering
    # because the clock can jump (no NTP yet after a reboot).
    index_lines = []
    ignored_index = 0
    for k in card.kinds[2]:
        if k.ext != "txt":
            continue
        try:
            entries = card.slot_entries(2, k)
        except FatError as e:
            problems.append("text %s: cannot list %s: %s" % (k.name, k.dir, e))
            continue
        days = []
        for s in sorted(entries):
            slot_probs = []
            try:
                tv = card.read_text_slot(entries[s], slot_bytes=k.slot_bytes,
                                         problems=slot_probs)
            except (FatError, OSError) as e:
                problems.append("%s: %s" % (k.slot_path(s), e))
                continue
            problems += ["%s: %s" % (k.slot_path(s), p) for p in slot_probs]
            text = tv.text
            if not text and not tv.tail:
                continue
            first = text.split(b"\n", 1)[0].decode("utf-8", "replace")
            m = HEADER_RE.match(first)
            day = m.group(1) if m else None
            if m and m.group(2) != k.name:
                summary.append("  %s slot %02d: header says kind=%s" % (k.name, s, m.group(2)))
            if since and day and day < since:
                continue
            notes += ["%s (%s): %s" % (k.slot_path(s), day or "no header", n)
                      for n in text_notes(tv)]
            lines = cardfmt.complete_lines(text)
            days.append((day or "slot_%02d_noheader" % s, s, len(text), len(lines),
                         len(tv.tail), len(tv.holes)))
            if want_text:
                d = os.path.join(outdir, "logs", k.name)
                os.makedirs(d, exist_ok=True)
                fn = os.path.join(d, (day or "slot_%02d_noheader" % s) + ".txt")
                if os.path.exists(fn):
                    fn = fn[:-4] + "_slot%02d.txt" % s
                with open(fn, "wb") as f:
                    f.write(text)
            if k.name == INDEX_KIND:
                if not m or m.group(2) != k.name:
                    # The firmware reads an index slot only under its day's header.
                    n = sum(1 for ln in lines[1:] if cardfmt.parse_index_line(ln))
                    if n:
                        problems.append("%s: %d index lines in a slot without an '%s' header, "
                                        "not used (the firmware ignores them)"
                                        % (k.slot_path(s), n, INDEX_KIND))
                    continue
                # The first line is the header; only complete lines count.
                for pos, raw in enumerate(lines[1:], 1):
                    parsed = cardfmt.parse_index_line(raw)
                    if parsed is None:
                        if raw.strip():
                            ignored_index += 1
                            notes.append("%s (%s): index line %d ignored (the firmware does "
                                         "not accept it): %r" % (k.slot_path(s), day, pos,
                                                                 raw[:80]))
                        continue
                    t, kname, slot, length, name = parsed
                    index_lines.append((day, s, pos, kname.decode("utf-8", "replace"), slot,
                                        length, name.decode("utf-8", "replace"), t))
        summary.append("text %-8s %d slots with data" % (k.name, len(days)))
        for day, s, nbytes, nlines, tail, holes in sorted(days):
            extra = ""
            if tail:
                extra += "  (unfinished last line of %d bytes not extracted)" % tail
            if holes:
                extra += "  (%d hole(s) skipped)" % holes
            summary.append("  %s  slot %02d  %8d bytes  %6d lines%s" % (
                day, s, nbytes, nlines, extra))

    if want_images:
        newest = {}
        for item in index_lines:
            key = (item[3], item[4])
            if key not in newest or item[:3] > newest[key][:3]:
                newest[key] = item
        overwritten = len(index_lines) - len(newest)
        counts = {}
        skipped = 0
        img_kinds = {k.name: k for k in card.kinds.get(3, []) if k.ext == "jpg"}
        entries_cache = {}
        for (kname, slot), item in sorted(newest.items(), key=lambda kv: kv[1][:3]):
            length, name, t = item[5], item[6], item[7]
            if since and _utc(t).strftime("%Y-%m-%d") < since:
                continue
            k = img_kinds.get(kname)
            if k is None or not 0 <= slot < k.slots:
                problems.append("index names %s slot %d, not on the card" % (kname, slot))
                continue
            if not 4 <= length <= cardfmt.max_image_bytes(k.slot_bytes):
                problems.append("%s slot %d: length %d does not fit the slot (4..%d)"
                                % (kname, slot, length, cardfmt.max_image_bytes(k.slot_bytes)))
                continue
            if kname not in entries_cache:
                try:
                    entries_cache[kname] = card.slot_entries(3, k)
                except FatError as e:
                    problems.append("images %s: cannot list %s: %s" % (kname, k.dir, e))
                    entries_cache[kname] = {}
            e = entries_cache[kname].get(slot)
            if e is None:
                problems.append("%s slot %d: slot file missing" % (kname, slot))
                continue
            want = cardfmt.image_sectors(length) * SECTOR
            slot_probs = []
            try:
                read, size = card.slot_reader(3, e, k.slot_bytes, slot_probs)
                buf = read(0, want)
            except (FatError, OSError) as err:
                problems.append("%s slot %d: %s" % (kname, slot, err))
                continue
            problems += ["%s slot %d: %s" % (kname, slot, p) for p in slot_probs]
            why = cardfmt.check_image(buf, length, t)
            if why:
                skipped += 1
                problems.append("%s slot %d (%s, %s): %s; skipped"
                                % (kname, slot, name, _utc(t).strftime("%Y-%m-%dT%H:%M:%SZ"),
                                   why))
                continue
            data = buf[:length]
            d = os.path.join(outdir, "images", kname)
            os.makedirs(d, exist_ok=True)
            fn = os.path.join(d, "%s_%s" % (_utc(t).strftime("%Y%m%dT%H%M%SZ"),
                                            _safe_name(name)))
            if os.path.exists(fn):
                fn = fn[:-4] + "_s%06d.jpg" % slot
            with open(fn, "wb") as f:
                f.write(data)
            counts[kname] = counts.get(kname, 0) + 1
        summary.append("images: %d index lines, %d extracted, %d older lines for reused slots"
                       % (len(index_lines), sum(counts.values()), overwritten))
        if skipped:
            summary.append("  %d image(s) skipped: the slot no longer holds the image its "
                           "newest index line names (see problems)" % skipped)
        if ignored_index:
            summary.append("  %d index line(s) ignored as the firmware does (cut short by a "
                           "write failure, #TRUNC, or malformed)" % ignored_index)
        for kname in sorted(counts):
            summary.append("  %-8s %d images" % (kname, counts[kname]))
    if notes:
        summary.append("notes:")
        summary += ["  " + n for n in notes]
    if problems:
        summary.append("problems:")
        summary += ["  " + p for p in problems]
    text = "\n".join(summary) + "\n"
    with open(os.path.join(outdir, "summary.txt"), "w") as f:
        f.write(text)
    return text


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("info", help="show partitions and manifests")
    p.add_argument("card")
    p = sub.add_parser("verify", help="check the layout; exit 1 on problems")
    p.add_argument("card")
    p.add_argument("--deep", action="store_true",
                   help="also read every text slot and check its zero tail")
    p = sub.add_parser("extract", help="copy logs and images off the card")
    p.add_argument("card")
    p.add_argument("outdir")
    p.add_argument("--since", help="only days on or after YYYY-MM-DD (UTC for images)")
    p.add_argument("--no-images", action="store_true")
    p.add_argument("--no-text", action="store_true", help="do not write the text files")
    p.add_argument("--force", action="store_true",
                   help="OUTDIR may be non-empty: delete its logs/, images/ and summary.txt "
                        "(an earlier extract) first")
    args = ap.parse_args(argv)
    try:
        if args.cmd == "verify":
            probs = verify_path(args.card, args.deep)
            for pr in probs:
                print("PROBLEM: " + pr)
            print("OK" if not probs else "%d problem(s)" % len(probs))
            return 1 if probs else 0
        card = Card(args.card)
        try:
            if args.cmd == "info":
                print(info(card))
            else:
                print(extract(card, args.outdir, args.since, not args.no_text,
                              not args.no_images, args.force), end="")
        finally:
            card.close()
        return 0
    except (FatError, OSError) as e:
        print("error: %s" % e, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
