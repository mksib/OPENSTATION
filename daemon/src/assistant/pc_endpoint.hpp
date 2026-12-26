#pragma once

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>

#include <arpa/inet.h>

namespace openstation::pc {

struct PcOrigin {
    std::string scheme;      // http or https
    std::string host_fmt;    // lowercased DNS/IPv4 or bracketed IPv6 ([...])
    int port = 0;
    std::string origin;      // canonical scheme://host[:port] (default port omitted)
    std::string chat_url;    // origin + /v1/chat/completions (appended once)
};

// Header-safe non-empty ASCII Bearer token (no spaces, controls or obs-text).
inline bool header_safe_key(const std::string& k) {
    if (k.empty() || k.size() > 512) return false;
    for (unsigned char c : k) if (c < 0x21 || c > 0x7E) return false;
    return true;
}

inline bool valid_ipv6_literal(const std::string& s) {
    if (s.empty()) return false;
    unsigned char buf[16];
    return ::inet_pton(AF_INET6, s.c_str(), buf) == 1;
}

inline bool valid_ipv4_literal(const std::string& s) {
    unsigned char buf[4];
    return ::inet_pton(AF_INET, s.c_str(), buf) == 1;
}

inline bool valid_dns_name(const std::string& host) {
    if (host.empty() || host.size() > 253) return false;
    // Pure digits and dots are an IPv4 candidate, never a DNS name.
    if (host.find_first_not_of("0123456789.") == std::string::npos) return false;
    size_t pos = 0;
    while (pos <= host.size()) {
        const auto dot = host.find('.', pos);
        const size_t end = dot == std::string::npos ? host.size() : dot;
        const std::string label = host.substr(pos, end - pos);
        if (label.empty() || label.size() > 63) return false;
        if (!std::isalnum(static_cast<unsigned char>(label.front())) ||
            !std::isalnum(static_cast<unsigned char>(label.back()))) return false;
        for (char c : label) {
            const unsigned char u = static_cast<unsigned char>(c);
            if (!(std::isalnum(u) || c == '-')) return false;
        }
        if (dot == std::string::npos) break;
        pos = dot + 1;
    }
    return true;
}

// Shared parser for assistant.pc_address: legacy host:port (HTTP) or explicit http(s):// origins.
// Accepts DNS names, IPv4 and bracketed IPv6. Rejects paths other than "/", userinfo, query, fragment,
// controls and invalid ports. Never follows redirects (callers set max_redirects=0).
inline bool parse_pc_origin(const std::string& raw, PcOrigin& out, std::string& err) {
    out = PcOrigin{};
    if (raw.empty() || raw.size() > 512) { err = "empty or overlong PC address"; return false; }
    for (unsigned char c : raw) {
        if (c <= 0x20 || c > 0x7E) { err = "invalid characters in PC address"; return false; }
    }
    if (raw.find('?') != std::string::npos || raw.find('#') != std::string::npos || raw.find('@') != std::string::npos ||
        raw.find('\\') != std::string::npos) {
        err = "query, fragment, credentials or backslash not allowed in PC address";
        return false;
    }
    std::string rest = raw;
    std::string scheme = "http";
    int def_port = 80;
    bool explicit_scheme = false;
    const auto scheme_pos = raw.find("://");
    if (scheme_pos != std::string::npos) {
        std::string sc = raw.substr(0, scheme_pos);
        for (char& c : sc) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (sc != "http" && sc != "https") { err = "PC scheme must be http or https"; return false; }
        explicit_scheme = true;
        scheme = sc;
        def_port = scheme == "https" ? 443 : 80;
        rest = raw.substr(scheme_pos + 3);
    }
    // Path: only "" or "/" allowed.
    const auto slash = rest.find('/');
    if (slash != std::string::npos) {
        if (slash + 1 != rest.size()) { err = "PC origin must not have a path"; return false; }
        rest.resize(slash);
    }
    if (rest.empty()) { err = "missing PC host"; return false; }

    std::string host;
    std::string port_s;
    bool bracketed = false;
    if (rest.front() == '[') {
        const auto close = rest.find(']');
        if (close == std::string::npos) { err = "unclosed IPv6 bracket"; return false; }
        bracketed = true;
        const std::string inside = rest.substr(1, close - 1);
        if (!valid_ipv6_literal(inside)) { err = "invalid IPv6 address"; return false; }
        char canon[INET6_ADDRSTRLEN] = {0};
        unsigned char b6[16];
        ::inet_pton(AF_INET6, inside.c_str(), b6);
        ::inet_ntop(AF_INET6, b6, canon, sizeof(canon));
        host = std::string("[") + canon + "]";
        if (close + 1 < rest.size()) {
            if (rest[close + 1] != ':') { err = "invalid text after IPv6 host"; return false; }
            port_s = rest.substr(close + 2);
        }
    } else {
        if (rest.find('[') != std::string::npos || rest.find(']') != std::string::npos ||
            rest.find(':') != rest.rfind(':')) {
            err = "IPv6 addresses must be bracketed";
            return false;
        }
        const auto colon = rest.rfind(':');
        if (colon == std::string::npos) {
            if (!explicit_scheme) { err = "legacy PC address requires host:port"; return false; }
            host = rest;
        } else {
            host = rest.substr(0, colon);
            port_s = rest.substr(colon + 1);
        }
        std::transform(host.begin(), host.end(), host.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (host.find_first_not_of("0123456789.") == std::string::npos) {
            if (!valid_ipv4_literal(host)) { err = "invalid IPv4 address"; return false; }
        } else if (!valid_dns_name(host)) {
            err = "invalid DNS host name";
            return false;
        }
    }

    int port = def_port;
    if (!port_s.empty() || (!rest.empty() && rest.back() == ':')) {
        if (port_s.empty() || port_s.size() > 5) { err = "invalid PC port"; return false; }
        for (char c : port_s) if (!std::isdigit(static_cast<unsigned char>(c))) { err = "invalid PC port"; return false; }
        port = std::atoi(port_s.c_str());
        if (port < 1 || port > 65535) { err = "invalid PC port"; return false; }
    }
    (void)bracketed;
    out.scheme = scheme;
    out.host_fmt = host;
    out.port = port;
    out.origin = scheme + "://" + host + (port == def_port ? std::string{} : (":" + std::to_string(port)));
    out.chat_url = out.origin + "/v1/chat/completions";
    return true;
}

inline std::string origin_key(const std::string& pc_address) {
    PcOrigin o;
    std::string err;
    return parse_pc_origin(pc_address, o, err) ? o.origin : std::string{};
}

} // namespace openstation::pc
