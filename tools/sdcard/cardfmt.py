"""On-card formats shared by prepare_sdcard.py and read_card.py, written to match the firmware
(code/components/jomjol_storage) exactly:

  * parse_manifest():      manifest.cpp parse_manifest(); parse_manifest_file() adds
                           storage_service.cpp's file checks (at most MANIFEST_MAX_BYTES bytes
                           and MAX_KINDS kinds per manifest)
  * text_view():           prealloc_text.cpp find_text_end() + day_end() + read_chunk():
                           where a day's text ends and what the firmware reads (NULs skipped)
  * parse_index_line():    prealloc_image.cpp PreallocImageStore::parse_index_line()
  * check_image():         prealloc_image.cpp read_locked(): trailer, CRC-32, JPEG markers
  * is_wlan_secret_path(): jomjol_helper/wlan_secret_path.cpp isWlanSecretFile()

Keep these in step with the firmware: the tests compare them with the C++ code where a compiler
and the ESP-IDF FatFS sources are available (hosttest/).
"""

import re
import struct
import zlib

SECTOR = 512
MIB = 1024 * 1024

# manifest.cpp
MAX_SLOTS = 1000000
MAX_TEXT_SLOTS = 400                 # PreallocTextLog::MAX_SLOTS
MAX_TEXT_BYTES = 256 * MIB
MIN_TEXT_BYTES = 4096
MAX_IMAGE_BYTES = 8 * MIB            # PreallocImageStore::MAX_SLOT_BYTES
MIN_IMAGE_BYTES = 1024               # PreallocImageStore::MIN_SLOT_BYTES
MAX_KIND = 32
MAX_DIR = 64
# storage_service.cpp
MANIFEST_MAX_BYTES = 4096
MAX_KINDS = 8
INDEX_KIND = "images"                # text kind that indexes every image store
# prealloc_text.cpp
VERIFY_SECTORS = 64                  # zero sectors that must follow the end of the text
MAX_LINE_SCAN_SECTORS = 64           # look back this far for the last '\n'
HEADER_PREFIX = b"# aiote slot day="
HEADER_RE = re.compile(rb"^# aiote slot day=(\d{4}-\d{2}-\d{2}) kind=(\S+)\s*$")
# prealloc_image.cpp
TRAILER_BYTES = 20
TRAILER_MAGIC = b"AIMG"
TRUNC_SUFFIX = b"#TRUNC"


class ManifestError(ValueError):
    pass


# ---------------------------------------------------------------------------------------------
# Manifests

class ManifestEntry:
    """One manifest line. ext is "txt", "jpg" or "" (not given)."""

    def __init__(self, kind, dir, slots, slot_bytes, ext):
        self.kind, self.dir, self.slots, self.slot_bytes, self.ext = \
            kind, dir, slots, slot_bytes, ext

    def __repr__(self):
        return "ManifestEntry(%r, %r, %d, %d, %r)" % (self.kind, self.dir, self.slots,
                                                      self.slot_bytes, self.ext)


def _is_kind_char(c):
    return (0x61 <= c <= 0x7A) or (0x41 <= c <= 0x5A) or (0x30 <= c <= 0x39) or c in b"_-"


def valid_kind(k):
    return 0 < len(k) <= MAX_KIND and all(_is_kind_char(c) for c in k)


def valid_dir(d):
    if not d or len(d) > MAX_DIR or d[:1] == b"/" or d[-1:] == b"/":
        return False
    for part in d.split(b"/"):
        if not part or part in (b".", b".."):
            return False
        if not all(_is_kind_char(c) or c == 0x2E for c in part):
            return False
    return True


def _parse_u32(s):
    if not s or len(s) > 10 or not all(0x30 <= c <= 0x39 for c in s):
        return None
    v = int(s)
    return v if v <= 0xFFFFFFFF else None


def parse_manifest(text, default_ext=None):
    """manifest.cpp parse_manifest(): bytes (or str) -> [ManifestEntry]. Raises ManifestError
    ("line N: why", the firmware's wording) for anything the firmware rejects. default_ext
    ("txt" or "jpg") is given to a line without ext= before the caps are checked, as the
    firmware does (it parses the log manifest with "txt" and the image manifest with "jpg"),
    so such a line gets that kind's caps."""
    if default_ext and default_ext not in ("txt", "jpg"):
        raise ManifestError("line 0: bad default ext")
    if isinstance(text, str):
        text = text.encode("utf-8")
    if b"\0" in text:
        raise ManifestError("line 0: NUL byte")
    out = []
    pos, line_no = 0, 0
    while pos < len(text):
        eol = text.find(b"\n", pos)
        if eol < 0:
            eol = len(text)
        line = text[pos:eol]
        pos = eol + 1
        line_no += 1
        if line.endswith(b"\r"):
            line = line[:-1]

        def fail(why):
            raise ManifestError("line %d: %s" % (line_no, why))

        have = {}
        i = 0
        n = len(line)
        while i < n:
            while i < n and line[i] in b" \t":
                i += 1
            if i >= n or line[i] == 0x23:          # '#'
                break
            j = i
            while j < n and line[j] not in b" \t":
                j += 1
            tok = line[i:j]
            i = j
            eq = tok.find(b"=")
            if eq <= 0:
                fail("token is not key=value")
            key, val = tok[:eq], tok[eq + 1:]
            have.setdefault("any", True)
            if key == b"kind":
                if "kind" in have:
                    fail("duplicate kind")
                if not valid_kind(val):
                    fail("bad kind")
                have["kind"] = val.decode("ascii")
            elif key == b"dir":
                if "dir" in have:
                    fail("duplicate dir")
                if not valid_dir(val):
                    fail("bad dir")
                have["dir"] = val.decode("ascii")
            elif key == b"slots":
                if "slots" in have:
                    fail("duplicate slots")
                v = _parse_u32(val)
                if v is None or v == 0 or v > MAX_SLOTS:
                    fail("bad slots")
                have["slots"] = v
            elif key == b"bytes":
                if "bytes" in have:
                    fail("duplicate bytes")
                v = _parse_u32(val)
                if v is None or v == 0 or v % 512:
                    fail("bad bytes")
                have["bytes"] = v
            elif key == b"ext":
                if "ext" in have:
                    fail("duplicate ext")
                if val not in (b"txt", b"jpg"):
                    fail("bad ext")
                have["ext"] = val.decode("ascii")
            # Unknown keys are ignored.
        if "any" not in have:
            continue
        if not all(k in have for k in ("kind", "dir", "slots", "bytes")):
            fail("missing kind, dir, slots or bytes")
        e = ManifestEntry(have["kind"], have["dir"], have["slots"], have["bytes"],
                          have.get("ext", default_ext or ""))
        if e.ext == "txt":
            if e.slots > MAX_TEXT_SLOTS:
                fail("too many text slots")
            if not MIN_TEXT_BYTES <= e.slot_bytes <= MAX_TEXT_BYTES:
                fail("bad text slot size")
        elif e.ext == "jpg":
            if not MIN_IMAGE_BYTES <= e.slot_bytes <= MAX_IMAGE_BYTES:
                fail("bad image slot size")
        elif e.slot_bytes > MAX_TEXT_BYTES:
            fail("slot too big")
        if any(x.kind == e.kind for x in out):
            fail("duplicate kind name")
        out.append(e)
    return out


def parse_manifest_file(data, default_ext=None):
    """storage_service.cpp read_manifest(): the size and kind-count checks, then the parser
    (with default_ext: "txt" for the log manifest, "jpg" for the image manifest). Any error
    means the firmware uses no kind of that manifest at all."""
    if len(data) > MANIFEST_MAX_BYTES:
        raise ManifestError("too big (%d bytes, the firmware reads at most %d)"
                            % (len(data), MANIFEST_MAX_BYTES))
    entries = parse_manifest(data, default_ext)
    if len(entries) > MAX_KINDS:
        raise ManifestError("too many kinds (max %d)" % MAX_KINDS)
    return entries


# ---------------------------------------------------------------------------------------------
# Text slots

def _zero(sec):
    return not sec.strip(b"\0")


def find_text_end(read_sector, sector_count, lo=1):
    """prealloc_text.cpp find_text_end(): the first all-zero sector at or after lo that is
    followed by VERIFY_SECTORS more zero sectors (or by the end of the slot); sector_count when
    the slot is full. A shorter zero run between text is a hole, not the end."""
    while True:
        hi = sector_count
        while lo < hi:
            mid = lo + (hi - lo) // 2
            if _zero(read_sector(mid)):
                hi = mid
            else:
                lo = mid + 1
        if lo >= sector_count:
            return sector_count
        stop = lo + 1 + VERIFY_SECTORS if sector_count - lo - 1 > VERIFY_SECTORS \
            else sector_count
        bad = None
        for s in range(lo + 1, stop):
            if not _zero(read_sector(s)):
                bad = s
                break
        if bad is None:
            return lo
        lo = bad + 1


def text_end(read_sector, sector_count):
    """prealloc_text.cpp day_end() for a slot on the card: (end, z). end is the byte position
    just after the last '\\n' in the MAX_LINE_SCAN_SECTORS sectors before sector z (z * 512 if
    there is none); z is find_text_end()'s result."""
    z = find_text_end(read_sector, sector_count, 1)
    end = z * SECTOR
    lower = z - MAX_LINE_SCAN_SECTORS if z > MAX_LINE_SCAN_SECTORS else 0
    for s in range(z - 1, lower - 1, -1):
        nl = read_sector(s).rfind(b"\n")
        if nl >= 0:
            end = s * SECTOR + nl + 1
            break
    return end, z


class TextView:
    """What the firmware reads from a text slot (read_day_chunk from offset 0 to the end).

    text:    bytes [0, end) with NUL bytes left out (holes from card faults are skipped)
    end:     byte position after the last complete line (see text_end())
    z:       first sector of the zero tail (sector_count if the slot is full)
    holes:   [(offset, length)] runs of NUL bytes inside [0, end)
    tail:    non-NUL bytes in [end, z * 512): an unfinished last line the firmware does not read
    after:   offset of the first non-zero byte at or after z * 512 (data the end search does
             not reach), or None
    """

    def __init__(self, text, end, z, holes, tail, after):
        self.text, self.end, self.z, self.holes, self.tail, self.after = \
            text, end, z, holes, tail, after


def nul_runs(data, base=0):
    return [(base + m.start(), m.end() - m.start()) for m in re.finditer(rb"\0+", data)]


def text_view(read, size, check_after=False):
    """read(offset, n) -> bytes of the slot; size: the slot's byte size."""
    sector_count = (size + SECTOR - 1) // SECTOR
    cache = {}

    def read_sector(s):
        b = cache.get(s)
        if b is None:
            b = read(s * SECTOR, SECTOR)
            if len(b) < SECTOR:
                b = b + bytes(SECTOR - len(b))
            cache[s] = b
        return b

    end, z = text_end(read_sector, sector_count)
    body = read(0, z * SECTOR) if z else b""
    if len(body) < z * SECTOR:
        body += bytes(z * SECTOR - len(body))
    raw = body[:end]
    # NUL runs inside the text are holes; not the zero padding at its very end (a slot with no
    # newline in reach, or one never written: sector 0 counts as text for the end search).
    holes = [h for h in nul_runs(raw) if h[0] + h[1] < len(raw)]
    tail = body[end:].replace(b"\0", b"")
    after = None
    if check_after and z < sector_count:
        pos = z * SECTOR
        chunk = 1 * MIB
        limit = sector_count * SECTOR
        while pos < limit:
            data = read(pos, min(chunk, limit - pos))
            if not data:
                break
            stripped = data.lstrip(b"\0")
            if stripped:
                after = pos + len(data) - len(stripped)
                break
            pos += len(data)
    return TextView(raw.replace(b"\0", b""), end, z, holes, tail, after)


def complete_lines(text):
    """The '\\n'-terminated lines of a text view (without the '\\n'); an unterminated last piece
    is left out, as the firmware's readers do."""
    parts = text.split(b"\n")
    return parts[:-1]


# ---------------------------------------------------------------------------------------------
# Image index lines and slots

def _parse_u64(s, maxv):
    if not s or len(s) > 20 or not all(0x30 <= c <= 0x39 for c in s):
        return None
    v = int(s)
    return v if v <= maxv else None


def parse_index_line(line):
    """PreallocImageStore::parse_index_line(): b"<unix_time>,<kind>,<slot>,<length>,<name>"
    (no '\\n') -> (unix_time, kind, slot, length, name) as (int, bytes, int, int, bytes), or None
    if the firmware would not accept it (malformed, or cut short by a write failure: "#TRUNC")."""
    if line.endswith(TRUNC_SUFFIX):
        return None
    commas = []
    for i, c in enumerate(line):
        if c == 0x2C:
            commas.append(i)
            if len(commas) == 4:
                break
    if len(commas) < 4:
        return None
    t = _parse_u64(line[:commas[0]], 0x7FFFFFFFFFFFFFFF)
    s = _parse_u64(line[commas[1] + 1:commas[2]], 0xFFFFFFFF)
    n = _parse_u64(line[commas[2] + 1:commas[3]], 0xFFFFFFFF)
    if t is None or s is None or n is None:
        return None
    if commas[1] == commas[0] + 1:
        return None   # empty kind
    return t, line[commas[0] + 1:commas[1]], s, n, line[commas[3] + 1:]


def max_image_bytes(slot_bytes):
    return slot_bytes - TRAILER_BYTES if slot_bytes > TRAILER_BYTES else 0


def image_sectors(length):
    """Sectors read (and written) for an image of `length` bytes, trailer included."""
    return (length + TRAILER_BYTES + SECTOR - 1) // SECTOR


def is_jpeg(b):
    return len(b) >= 4 and b[0] == 0xFF and b[1] == 0xD8 and b[-2] == 0xFF and b[-1] == 0xD9


def make_trailer(length, unix_time, jpeg):
    return TRAILER_MAGIC + struct.pack("<IqI", length, unix_time, zlib.crc32(jpeg) & 0xFFFFFFFF)


def read_trailer(last_sector):
    """(magic, length, unix_time, crc) from the last 20 bytes of a sector."""
    t = last_sector[SECTOR - TRAILER_BYTES:SECTOR]
    length, unix_time, crc = struct.unpack("<IqI", t[4:])
    return t[:4], length, unix_time, crc


def check_image(buf, length, unix_time=None):
    """PreallocImageStore::read_locked() on buf (image_sectors(length) * 512 bytes from the
    slot's start). Returns None if the slot holds exactly this image, else why not."""
    nsec = image_sectors(length)
    if len(buf) < nsec * SECTOR:
        return "slot is shorter than the image and its trailer"
    magic, tlen, ttime, tcrc = read_trailer(buf[(nsec - 1) * SECTOR:nsec * SECTOR])
    if magic != TRAILER_MAGIC:
        return "no image trailer where the index length puts it (torn write, or the slot " \
               "was rewritten after this index line)"
    if tlen != length:
        return "trailer length %d, index length %d (the slot was rewritten after this index " \
               "line)" % (tlen, length)
    if unix_time is not None and ttime != unix_time:
        return "trailer time %d, index time %d (the slot was rewritten after this index line)" \
               % (ttime, unix_time)
    data = buf[:length]
    if not is_jpeg(data):
        return "no JPEG start/end marker"
    if zlib.crc32(data) & 0xFFFFFFFF != tcrc:
        return "CRC-32 does not match the trailer (torn or damaged write)"
    return None


# ---------------------------------------------------------------------------------------------
# wlan.ini (WiFi and HTTP passwords)

def _wlan_char_matches(c, pattern):
    if c >= 0x80:
        return 0x41 <= pattern <= 0x5A
    return (c - 0x20 if 0x61 <= c <= 0x7A else c) == pattern


def is_wlan_secret_name(name):
    """wlan_secret_path.cpp isWlanSecretName(): one path component names wlan.ini or a copy of
    it (wlan.ini.bak, ...; any case; leading spaces; FAT short names: WLANIN~1.TMP, and the
    hashed ones after many collisions, FatFs WLA~1A2B.TMP and Windows WL1A2B~1.TMP, so any
    name starting with "WL" that holds a '~')."""
    b = name.encode("utf-8") if isinstance(name, str) else name
    b = b.lstrip(b" ")
    pat = b"WLAN.INI"
    if len(b) >= len(pat) and all(_wlan_char_matches(b[i], pat[i]) for i in range(len(pat))):
        return True
    return (len(b) >= 2 and _wlan_char_matches(b[0], 0x57) and _wlan_char_matches(b[1], 0x4C)
            and b"~" in b)


def is_wlan_secret_path(path):
    """wlan_secret_path.cpp isWlanSecretFile(): any component of the path ('/' or '\\\\'
    separated, a control character ends it) names a wlan.ini file."""
    b = path.encode("utf-8") if isinstance(path, str) else path
    for i, c in enumerate(b):
        if c < 0x20:
            b = b[:i]
            break
    return any(is_wlan_secret_name(p) for p in re.split(rb"[/\\]", b))
