// Host header rules of the DNS rebinding check (see host_check.h).
// No ESP-IDF dependencies: also built by the host tests (test/host).
#include "host_check.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>


static bool all_digits(const std::string &s)
{
    if (s.empty()) {
        return false;
    }
    for (char c : s) {
        if (!isdigit((unsigned char)c)) {
            return false;
        }
    }
    return true;
}

static bool only_digits_and_dots(const std::string &s)
{
    for (char c : s) {
        if (!isdigit((unsigned char)c) && (c != '.')) {
            return false;
        }
    }
    return true;
}

static std::string to_lower(const std::string &s)
{
    std::string out(s);
    for (char &c : out) {
        c = (char)tolower((unsigned char)c);
    }
    return out;
}

bool host_is_ipv4_literal(const std::string &s)
{
    int parts = 0;
    size_t start = 0;
    while (true) {
        size_t dot = s.find('.', start);
        std::string part = s.substr(start, (dot == std::string::npos) ? std::string::npos : dot - start);
        if (!all_digits(part) || (part.size() > 3) || ((part.size() > 1) && (part[0] == '0'))) {
            return false;   // empty, not decimal, too long, or a leading zero (octal in some parsers)
        }
        if (atoi(part.c_str()) > 255) {
            return false;
        }
        parts++;
        if (dot == std::string::npos) {
            break;
        }
        start = dot + 1;
    }
    return parts == 4;
}

// ":port" suffix (the colon included), or empty
static bool valid_port_suffix(const std::string &s)
{
    if (s.empty()) {
        return true;
    }
    if (s[0] != ':') {
        return false;
    }
    std::string port = s.substr(1);
    return all_digits(port) && (port.size() <= 5) && (atol(port.c_str()) <= 65535);
}

// Inside of "[...]": hex digits, ':' and '.' (IPv4-mapped form), at least two ':'
static bool valid_ipv6_literal(const std::string &s)
{
    if ((s.size() < 2) || (s.size() > 45)) {
        return false;
    }
    int colons = 0;
    for (char c : s) {
        if (c == ':') {
            colons++;
        }
        else if (!isxdigit((unsigned char)c) && (c != '.')) {
            return false;
        }
    }
    return colons >= 2;
}

bool host_header_allowed(const char *host_header, const char *hostname, const std::vector<std::string> &allowed_hosts)
{
    if ((host_header == nullptr) || (host_header[0] == '\0')) {
        return false;
    }
    std::string value(host_header);

    if (value[0] == '[') {      // IPv6 address literal, e.g. [fe80::1]:80
        size_t close = value.find(']');
        return (close != std::string::npos) && valid_ipv6_literal(value.substr(1, close - 1)) &&
               valid_port_suffix(value.substr(close + 1));
    }

    std::string host = value;
    size_t colon = value.find(':');
    if (colon != std::string::npos) {
        if (!valid_port_suffix(value.substr(colon))) {
            return false;       // bad port, or a second ':' (an IPv6 literal must be in brackets)
        }
        host.resize(colon);
    }
    if (!host.empty() && (host.back() == '.')) {
        host.pop_back();        // Fully qualified form "name."
    }
    if (host.empty()) {
        return false;
    }

    if (only_digits_and_dots(host)) {
        return host_is_ipv4_literal(host);  // never a name: "1.2.3" is refused, not looked up
    }

    host = to_lower(host);
    if ((hostname != nullptr) && (hostname[0] != '\0')) {
        std::string own = to_lower(hostname);
        if ((host == own) || (host == own + ".local")) {
            return true;
        }
    }
    for (const std::string &allowed : allowed_hosts) {
        if (!allowed.empty() && (host == allowed)) {
            return true;
        }
    }
    return false;
}

static bool valid_dns_name(const std::string &name)
{
    if (name.empty() || (name.size() > 253)) {
        return false;
    }
    size_t label = 0;
    for (char c : name) {
        if (c == '.') {
            if (label == 0) {
                return false;   // empty label
            }
            label = 0;
            continue;
        }
        if (!isalnum((unsigned char)c) && (c != '-') && (c != '_')) {
            return false;
        }
        if (++label > 63) {
            return false;
        }
    }
    return label > 0;
}

std::vector<std::string> host_check_parse_list(const std::string &list, std::string *rejected)
{
    std::vector<std::string> out;
    std::string name;
    for (size_t i = 0; i <= list.size(); i++) {
        char c = (i < list.size()) ? list[i] : ',';
        if ((c == ',') || (c == ' ') || (c == '\t') || (c == '\r') || (c == '\n')) {
            if (!name.empty()) {
                std::string entry = to_lower(name);
                if (entry.back() == '.') {
                    entry.pop_back();
                }
                if (only_digits_and_dots(entry)) {
                    // An IPv4 literal is always allowed anyway; anything else made of digits and dots is
                    // never a valid name for this list.
                    if (!host_is_ipv4_literal(entry) && (rejected != nullptr)) {
                        *rejected += (rejected->empty() ? "" : ",") + name;
                    }
                }
                else if (valid_dns_name(entry)) {
                    out.push_back(entry);
                }
                else if (rejected != nullptr) {
                    *rejected += (rejected->empty() ? "" : ",") + name;
                }
            }
            name.clear();
            continue;
        }
        name += c;
    }
    return out;
}
