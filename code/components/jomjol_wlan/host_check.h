// Host header rules of the DNS rebinding check (basic_auth_host_ok()).
// No ESP-IDF dependencies: also built by the host tests (test/host).
#pragma once

#include <string>
#include <vector>

/* True if host_header (the Host header value exactly as received, non-empty) names this device:
 * - an IPv4 address literal: exactly four dotted decimal parts, each 0-255, no leading zeros
 *   ("1.2.3", "0x7f.1", "1.2.3.04" and "1.2.3.4 " are refused),
 * - an IPv6 address literal in brackets ("[fe80::1]"),
 * - the device hostname, "hostname.local", or one of allowed_hosts (case-insensitive; a single
 *   trailing '.' of the fully qualified form is ignored),
 * each optionally followed by ":port" (1-5 digits). Anything else is refused, in particular
 * "hostname.<anything else>" (an attacker's domain can be named like that).
 * hostname may be NULL or empty (then only literals and allowed_hosts match).
 * allowed_hosts: lower-case names as host_check_parse_list() returns them. */
bool host_header_allowed(const char *host_header, const char *hostname, const std::vector<std::string> &allowed_hosts);

/* True if s is an IPv4 address literal by the strict rule above (no port). */
bool host_is_ipv4_literal(const std::string &s);

/* Parse the AllowedHosts setting: names separated by commas and / or spaces / tabs. Each name is
 * lower-cased and a single trailing '.' removed. A name that is not a plain DNS name (letters,
 * digits, '-', '.', '_'; at most 253 characters; no empty label) or that looks like an IPv4
 * address is skipped and appended to *rejected (comma separated) if rejected is not NULL.
 * IP address literals never need to be listed: they are always allowed. */
std::vector<std::string> host_check_parse_list(const std::string &list, std::string *rejected = nullptr);
