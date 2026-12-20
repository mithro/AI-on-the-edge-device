#!/usr/bin/env python3
"""Read back an AI-on-the-Edge card (image file or device, opened read only).

  read_card.py info    CARD           partitions, volumes and manifests
  read_card.py verify  CARD [--deep]  MBR, manifests, slot sizes and contiguity
  read_card.py extract CARD OUTDIR    text slots -> OUTDIR/logs/<kind>/<day>.txt,
                                      images (via the image index) -> OUTDIR/images/<kind>/

Text slots are trimmed at the first NUL byte. Images are cut to the length recorded in the
image index (partition 2, log/images); the rest of an image slot is old data and is ignored.
A slot whose FAT chain is damaged is read straight from its first cluster for the slot size
(slot files are contiguous by construction) and the damage is listed under problems.
"""

import argparse
import datetime
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fatfs  # noqa: E402
from fatfs import MIB, SECTOR, FatError, FatVolume, ceil_div, fmt_size  # noqa: E402

EXPECTED = {1: ("AIOTE_RO", 16, (0x04, 0x06, 0x0E)),
            2: ("AIOTE_LOG", 32, (0x0B, 0x0C)),
            3: ("AIOTE_IMG", 32, (0x0B, 0x0C))}
MANIFEST_PATH = {2: "/log/manifest.txt", 3: "/manifest.txt"}
DEFAULT_EXT = {2: "txt", 3: "jpg"}
MANIFEST_RE = re.compile(
    r"^kind=([a-z][a-z0-9_]*) dir=(\S+) slots=(\d+) bytes=(\d+)(?: ext=(txt|jpg))?$")
HEADER_RE = re.compile(r"^# aiote slot day=(\d{4}-\d{2}-\d{2}) kind=(\S+)\s*$")
INDEX_KIND = "images"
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
    """Manifest lines -> [Kind]. A line without ext= gets default_ext (txt on partition 2,
    jpg on partition 3). Lines may end in \\r\\n."""
    kinds = []
    for n, line in enumerate(text.split("\n"), 1):
        line = line.rstrip("\r")
        if not line.strip():
            continue
        m = MANIFEST_RE.match(line)
        if not m:
            raise FatError("manifest line %d not understood: %r" % (n, line))
        kinds.append(Kind(m.group(1), m.group(2).strip("/"), int(m.group(3)), int(m.group(4)),
                          m.group(5) or default_ext))
    return kinds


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
                self.kinds[idx] = parse_manifest(v.read_path(mpath).decode("ascii"),
                                                 DEFAULT_EXT[idx])
            except (FatError, UnicodeDecodeError) as e:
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
                m = re.match(r"^slot_(\d{2})\.txt$", e.name, re.I)
                if m and not e.is_dir:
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

    def read_text_slot(self, entry, chunk=64 * 1024, slot_bytes=None, problems=None):
        """Slot contents up to the first NUL byte. If the slot's FAT chain is damaged and
        `problems` is a list, the problem is added there and the slot is read raw from its
        first cluster for slot_bytes (default: the size in its directory entry)."""
        v = self.vols[2]
        out = bytearray()
        try:
            off, n, contiguous = v.extent(entry)
            if not contiguous:
                data = v.read_file(entry)
                return data.split(b"\0", 1)[0]
        except FatError as e:
            if problems is None:
                raise
            problems.append("%s; read raw from its first cluster" % e)
            data = self.read_raw(2, entry, slot_bytes or entry.size)
            return data.split(b"\0", 1)[0]
        pos, end = 0, entry.size
        while pos < end:
            self.f.seek(v.offset + off + pos)
            data = self.f.read(min(chunk, end - pos))
            if not data:
                break
            z = data.find(b"\0")
            if z >= 0:
                out += data[:z]
                break
            out += data
            pos += len(data)
        return bytes(out)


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
        probs.append("partition %d: manifest: %s" % (idx, err))
    for idx in (2, 3):
        if idx in card.vols and idx not in card.kinds and idx not in card.manifest_errors:
            probs.append("partition %d: no manifest" % idx)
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
            entries = card.slot_entries(idx, k)
            extra = set(entries) - set(range(k.slots))
            if extra:
                notes.append("partition %d kind %s: %d files beyond the manifest's slot count"
                             % (idx, k.name, len(extra)))
            missing = sized = fragmented = shared = 0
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
                for c in cl:
                    if used[c]:
                        shared += 1
                    used[c] = 1
            for count, what in ((missing, "missing"), (sized, "wrong size"),
                                (fragmented, "fragmented"), (shared, "shared clusters")):
                if count > 3:
                    probs.append("partition %d kind %s: %d slot files %s in total"
                                 % (idx, k.name, count, what))
            if deep and idx == 2:
                for s, e in sorted(entries.items()):
                    bad = _text_tail_problem(card, e)
                    if bad:
                        probs.append("%s: %s" % (k.slot_path(s), bad))
    return probs


def _text_tail_problem(card, entry):
    """The firmware finds a text slot's end by binary search for the first all-zero sector, so
    everything after that sector must be zero too."""
    v = card.vols[2]
    data = v.read_file(entry)
    zero = bytes(SECTOR)
    first = None
    for i in range(0, len(data), SECTOR):
        if data[i:i + SECTOR] == zero:
            first = i
            break
    if first is None:
        return None if b"\0" not in data else "partly written sectors but no all-zero sector"
    if data[first:].strip(b"\0"):
        return "non-zero data after the first all-zero sector (offset %d)" % first
    return None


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


def extract(card, outdir, since=None, want_text=True, want_images=True):
    """Returns the summary text. A damaged slot (or directory) is reported under problems and
    the rest is still extracted."""
    summary = []
    problems = []
    os.makedirs(outdir, exist_ok=True)
    if 2 not in card.kinds:
        raise FatError("partition 2 has no readable manifest")
    # (day, slot, line number, kind, image slot, length, name, unix time). The newest line for
    # an image slot is the last one in slot-day order: the unix time is not used for ordering
    # because the clock can jump (no NTP yet after a reboot).
    index_lines = []
    for k in card.kinds[2]:
        try:
            entries = card.slot_entries(2, k)
        except FatError as e:
            problems.append("text %s: cannot list %s: %s" % (k.name, k.dir, e))
            continue
        days = []
        for s in sorted(entries):
            slot_probs = []
            try:
                text = card.read_text_slot(entries[s], slot_bytes=k.slot_bytes,
                                           problems=slot_probs)
            except (FatError, OSError) as e:
                problems.append("%s: %s" % (k.slot_path(s), e))
                continue
            problems += ["%s: %s" % (k.slot_path(s), p) for p in slot_probs]
            if not text:
                continue
            first = text.split(b"\n", 1)[0].decode("utf-8", "replace")
            m = HEADER_RE.match(first)
            day = m.group(1) if m else None
            if m and m.group(2) != k.name:
                summary.append("  %s slot %02d: header says kind=%s" % (k.name, s, m.group(2)))
            if since and day and day < since:
                continue
            lines = text.count(b"\n")
            partial = not text.endswith(b"\n")
            days.append((day or "slot_%02d_noheader" % s, s, len(text), lines, partial))
            if want_text:
                d = os.path.join(outdir, "logs", k.name)
                os.makedirs(d, exist_ok=True)
                fn = os.path.join(d, (day or "slot_%02d_noheader" % s) + ".txt")
                if os.path.exists(fn):
                    fn = fn[:-4] + "_slot%02d.txt" % s
                with open(fn, "wb") as f:
                    f.write(text)
            if k.name == INDEX_KIND:
                for pos, raw in enumerate(text.split(b"\n")):
                    line = raw.decode("utf-8", "replace").strip()
                    if not line or line.startswith("#"):
                        continue
                    parts = line.split(",", 4)
                    try:
                        index_lines.append((day or "", s, pos, parts[1], int(parts[2]),
                                            int(parts[3]), parts[4], int(parts[0])))
                    except (IndexError, ValueError):
                        summary.append("  bad image index line in %s: %r" % (day, line[:80]))
        summary.append("text %-8s %d slots with data" % (k.name, len(days)))
        for day, s, nbytes, lines, partial in sorted(days):
            summary.append("  %s  slot %02d  %8d bytes  %6d lines%s" % (
                day, s, nbytes, lines, "  (last line unfinished)" if partial else ""))

    if want_images:
        newest = {}
        for item in index_lines:
            key = (item[3], item[4])
            if key not in newest or item[:3] > newest[key][:3]:
                newest[key] = item
        overwritten = len(index_lines) - len(newest)
        counts = {}
        img_kinds = {k.name: k for k in card.kinds.get(3, [])}
        entries_cache = {}
        for (kname, slot), item in sorted(newest.items(), key=lambda kv: kv[1][:3]):
            length, name, t = item[5], item[6], item[7]
            if since and _utc(t).strftime("%Y-%m-%d") < since:
                continue
            k = img_kinds.get(kname)
            if k is None or not 0 <= slot < k.slots:
                problems.append("index names %s slot %d, not on the card" % (kname, slot))
                continue
            if length <= 0 or length > k.slot_bytes:
                problems.append("%s slot %d: length %d does not fit the slot"
                                % (kname, slot, length))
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
            try:
                data = card.vols[3].read_file(e, length)
            except FatError as err:
                problems.append("%s slot %d: %s; read raw from its first cluster"
                                % (kname, slot, err))
                try:
                    data = card.read_raw(3, e, length)
                except (FatError, OSError) as err2:
                    problems.append("%s slot %d: %s" % (kname, slot, err2))
                    continue
            if data[:2] != b"\xff\xd8":
                problems.append("%s slot %d (%s): no JPEG start marker, skipped"
                                % (kname, slot, name))
                continue
            if data[-2:] != b"\xff\xd9":
                problems.append("%s slot %d (%s): no JPEG end marker at the index length"
                                % (kname, slot, name))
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
        for kname in sorted(counts):
            summary.append("  %-8s %d images" % (kname, counts[kname]))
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
                              not args.no_images), end="")
        finally:
            card.close()
        return 0
    except (FatError, OSError) as e:
        print("error: %s" % e, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
