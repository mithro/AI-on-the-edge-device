// Parser for the slot manifests written by tools/sdcard/prepare_sdcard.py.
// See STORAGE_DESIGN.md ("Manifests"). One line per kind:
//   kind=<name> dir=<path relative to mount> slots=<N> bytes=<slot size> [ext=txt|jpg]
// Blank lines and '#' comments (whole line or from a token starting with '#') are ignored,
// and so are unknown keys. Anything else that is wrong rejects the whole manifest.
//
// Sanity caps (so a bad manifest cannot make the firmware allocate huge tables and crash-loop):
//   ext=txt: slots 1..400 (PreallocTextLog::MAX_SLOTS), bytes 4096..256 MiB
//   ext=jpg: slots 1..1000000, bytes 1024..8 MiB (PreallocImageStore::MAX_SLOT_BYTES)
//   no ext:  slots 1..1000000, bytes 512..256 MiB (the writers check their own caps again)
#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct ManifestEntry {
    std::string kind;   // [A-Za-z0-9_-], 1..32 chars, unique within a manifest
    std::string dir;    // relative path: [A-Za-z0-9_./-], no leading '/', no "." or ".." parts
    uint32_t slots = 0; // see the caps above
    uint32_t bytes = 0; // multiple of 512, see the caps above
    std::string ext;    // "txt", "jpg" or empty when not given
};

// Returns false (and clears out) on any error; error then says which line and why.
bool parse_manifest(const std::string &text, std::vector<ManifestEntry> &out,
                    std::string *error = nullptr);
const ManifestEntry *manifest_find(const std::vector<ManifestEntry> &entries,
                                   const std::string &kind);
