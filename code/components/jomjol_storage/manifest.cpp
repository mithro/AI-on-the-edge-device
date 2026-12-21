// Strict parser for the slot manifests. See manifest.h.
#include "manifest.h"

#include <cstdio>

namespace {

const uint32_t MAX_SLOTS = 1000000;
const uint32_t MAX_TEXT_SLOTS = 400;                  // PreallocTextLog::MAX_SLOTS
const uint32_t MAX_TEXT_BYTES = 256u * 1024 * 1024;
const uint32_t MIN_TEXT_BYTES = 4096;
const uint32_t MAX_IMAGE_BYTES = 8u * 1024 * 1024;    // PreallocImageStore::MAX_SLOT_BYTES
const uint32_t MIN_IMAGE_BYTES = 1024;                // room for a JPEG and its trailer
const size_t MAX_KIND = 32;
const size_t MAX_DIR = 64;

bool is_kind_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '-';
}

bool valid_kind(const std::string &k)
{
    if (k.empty() || k.size() > MAX_KIND) {
        return false;
    }
    for (char c : k) {
        if (!is_kind_char(c)) {
            return false;
        }
    }
    return true;
}

bool valid_dir(const std::string &d)
{
    if (d.empty() || d.size() > MAX_DIR || d[0] == '/' || d[d.size() - 1] == '/') {
        return false;
    }
    size_t start = 0;
    while (start <= d.size()) {
        size_t end = d.find('/', start);
        if (end == std::string::npos) {
            end = d.size();
        }
        std::string part = d.substr(start, end - start);
        if (part.empty() || part == "." || part == "..") {
            return false;
        }
        for (char c : part) {
            if (!is_kind_char(c) && c != '.') {
                return false;
            }
        }
        start = end + 1;
    }
    return true;
}

bool parse_u32(const std::string &s, uint32_t &v)
{
    if (s.empty() || s.size() > 10) {
        return false;
    }
    unsigned long long x = 0;
    for (char c : s) {
        if (c < '0' || c > '9') {
            return false;
        }
        x = x * 10 + (unsigned)(c - '0');
    }
    if (x > 0xffffffffULL) {
        return false;
    }
    v = (uint32_t)x;
    return true;
}

bool fail(std::string *error, unsigned line, const char *why, std::vector<ManifestEntry> &out)
{
    out.clear();
    if (error) {
        char buf[96];
        snprintf(buf, sizeof(buf), "line %u: %s", line, why);
        *error = buf;
    }
    return false;
}

}  // namespace

bool parse_manifest(const std::string &text, std::vector<ManifestEntry> &out,
                    std::string *error, const char *default_ext)
{
    const std::string def = default_ext ? default_ext : "";
    if (!def.empty() && def != "txt" && def != "jpg") {
        return fail(error, 0, "bad default ext", out);
    }
    out.clear();
    if (error) {
        error->clear();
    }
    if (text.find('\0') != std::string::npos) {
        return fail(error, 0, "NUL byte", out);
    }
    unsigned line_no = 0;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) {
            eol = text.size();
        }
        std::string line = text.substr(pos, eol - pos);
        pos = eol + 1;
        line_no++;
        if (!line.empty() && line[line.size() - 1] == '\r') {
            line.resize(line.size() - 1);
        }

        ManifestEntry e;
        bool have_kind = false, have_dir = false, have_slots = false, have_bytes = false;
        bool have_ext = false, any = false;
        size_t i = 0;
        while (i < line.size()) {
            while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
                i++;
            }
            if (i >= line.size() || line[i] == '#') {
                break;
            }
            size_t j = i;
            while (j < line.size() && line[j] != ' ' && line[j] != '\t') {
                j++;
            }
            std::string tok = line.substr(i, j - i);
            i = j;
            size_t eq = tok.find('=');
            if (eq == std::string::npos || eq == 0) {
                return fail(error, line_no, "token is not key=value", out);
            }
            std::string key = tok.substr(0, eq), val = tok.substr(eq + 1);
            any = true;
            if (key == "kind") {
                if (have_kind) {
                    return fail(error, line_no, "duplicate kind", out);
                }
                if (!valid_kind(val)) {
                    return fail(error, line_no, "bad kind", out);
                }
                e.kind = val;
                have_kind = true;
            } else if (key == "dir") {
                if (have_dir) {
                    return fail(error, line_no, "duplicate dir", out);
                }
                if (!valid_dir(val)) {
                    return fail(error, line_no, "bad dir", out);
                }
                e.dir = val;
                have_dir = true;
            } else if (key == "slots") {
                if (have_slots) {
                    return fail(error, line_no, "duplicate slots", out);
                }
                if (!parse_u32(val, e.slots) || e.slots == 0 || e.slots > MAX_SLOTS) {
                    return fail(error, line_no, "bad slots", out);
                }
                have_slots = true;
            } else if (key == "bytes") {
                if (have_bytes) {
                    return fail(error, line_no, "duplicate bytes", out);
                }
                if (!parse_u32(val, e.bytes) || e.bytes == 0 || e.bytes % 512 != 0) {
                    return fail(error, line_no, "bad bytes", out);
                }
                have_bytes = true;
            } else if (key == "ext") {
                if (have_ext) {
                    return fail(error, line_no, "duplicate ext", out);
                }
                if (val != "txt" && val != "jpg") {
                    return fail(error, line_no, "bad ext", out);
                }
                e.ext = val;
                have_ext = true;
            }
            // Unknown keys are ignored.
        }
        if (!any) {
            continue;
        }
        if (!have_kind || !have_dir || !have_slots || !have_bytes) {
            return fail(error, line_no, "missing kind, dir, slots or bytes", out);
        }
        if (!have_ext) {
            e.ext = def;
        }
        if (e.ext == "txt") {
            if (e.slots > MAX_TEXT_SLOTS) {
                return fail(error, line_no, "too many text slots", out);
            }
            if (e.bytes < MIN_TEXT_BYTES || e.bytes > MAX_TEXT_BYTES) {
                return fail(error, line_no, "bad text slot size", out);
            }
        } else if (e.ext == "jpg") {
            if (e.bytes < MIN_IMAGE_BYTES || e.bytes > MAX_IMAGE_BYTES) {
                return fail(error, line_no, "bad image slot size", out);
            }
        } else if (e.bytes > MAX_TEXT_BYTES) {
            return fail(error, line_no, "slot too big", out);
        }
        if (manifest_find(out, e.kind)) {
            return fail(error, line_no, "duplicate kind name", out);
        }
        out.push_back(e);
    }
    return true;
}

const ManifestEntry *manifest_find(const std::vector<ManifestEntry> &entries,
                                   const std::string &kind)
{
    for (const ManifestEntry &e : entries) {
        if (e.kind == kind) {
            return &e;
        }
    }
    return nullptr;
}
