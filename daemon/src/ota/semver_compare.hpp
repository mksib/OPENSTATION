#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

namespace openstation {

inline int compare_semver(const std::string& a, const std::string& b) {
    struct ParsedSemver {
        std::vector<uint64_t> core;
        std::vector<std::string> prerelease;
    };
    auto parse_ver = [](const std::string& s) {
        ParsedSemver out;
        size_t i = 0;
        while (i < s.size() && (s[i] == 'v' || s[i] == 'V')) ++i;
        while (i < s.size()) {
            if (std::isdigit(static_cast<unsigned char>(s[i]))) {
                uint64_t v = 0;
                while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
                    uint64_t d = static_cast<uint64_t>(s[i] - '0');
                    if (v > (UINT64_MAX - d) / 10ULL) {
                        v = UINT64_MAX;
                    } else {
                        v = v * 10ULL + d;
                    }
                    ++i;
                }
                out.core.push_back(v);
            } else if (s[i] == '.') {
                ++i;
            } else {
                break;
            }
        }
        while (out.core.size() < 3) out.core.push_back(0);
        if (i < s.size() && s[i] == '-') {
            ++i;
            size_t end = s.find('+', i);
            std::string pre = (end == std::string::npos) ? s.substr(i) : s.substr(i, end - i);
            size_t p = 0;
            while (p <= pre.size()) {
                size_t dot = pre.find('.', p);
                std::string tok = (dot == std::string::npos) ? pre.substr(p) : pre.substr(p, dot - p);
                if (!tok.empty()) out.prerelease.push_back(std::move(tok));
                if (dot == std::string::npos) break;
                p = dot + 1;
            }
        }
        return out;
    };
    auto is_all_digits = [](const std::string& tok) {
        if (tok.empty()) return false;
        for (unsigned char c : tok) {
            if (!std::isdigit(c)) return false;
        }
        return true;
    };
    auto parse_u64_sat = [](const std::string& tok) {
        uint64_t v = 0;
        for (char c : tok) {
            uint64_t d = static_cast<uint64_t>(c - '0');
            if (v > (UINT64_MAX - d) / 10ULL) return UINT64_MAX;
            v = v * 10ULL + d;
        }
        return v;
    };
    // Numeric-aware comparison of mixed alphanumeric tokens ("test_10" > "test_9"):
    // compare alternating digit / non-digit runs left to right.
    auto compare_alnum_token = [&](const std::string& ta, const std::string& tb) {
        size_t ia = 0, ib = 0;
        while (ia < ta.size() && ib < tb.size()) {
            const bool da = std::isdigit(static_cast<unsigned char>(ta[ia])) != 0;
            const bool db = std::isdigit(static_cast<unsigned char>(tb[ib])) != 0;
            if (da != db) return da ? -1 : 1;
            size_t ea = ia + 1, eb = ib + 1;
            while (ea < ta.size() && (std::isdigit(static_cast<unsigned char>(ta[ea])) != 0) == da) ++ea;
            while (eb < tb.size() && (std::isdigit(static_cast<unsigned char>(tb[eb])) != 0) == db) ++eb;
            const std::string ra = ta.substr(ia, ea - ia);
            const std::string rb = tb.substr(ib, eb - ib);
            if (da) {
                const uint64_t va = parse_u64_sat(ra);
                const uint64_t vb = parse_u64_sat(rb);
                if (va != vb) return va < vb ? -1 : 1;
            } else if (ra != rb) {
                return ra < rb ? -1 : 1;
            }
            ia = ea;
            ib = eb;
        }
        if (ia != ta.size() || ib != tb.size()) return ia < ta.size() ? 1 : -1;
        return 0;
    };

    const auto pa = parse_ver(a);
    const auto pb = parse_ver(b);
    const size_t n = std::max(pa.core.size(), pb.core.size());
    for (size_t i = 0; i < n; ++i) {
        uint64_t va = i < pa.core.size() ? pa.core[i] : 0;
        uint64_t vb = i < pb.core.size() ? pb.core[i] : 0;
        if (va < vb) return -1;
        if (va > vb) return 1;
    }
    const bool a_pre = !pa.prerelease.empty();
    const bool b_pre = !pb.prerelease.empty();
    if (!a_pre && !b_pre) return 0;
    if (!a_pre && b_pre) return 1;
    if (a_pre && !b_pre) return -1;
    const size_t pn = std::min(pa.prerelease.size(), pb.prerelease.size());
    for (size_t i = 0; i < pn; ++i) {
        const auto& ta = pa.prerelease[i];
        const auto& tb = pb.prerelease[i];
        if (ta == tb) continue;
        const bool na = is_all_digits(ta);
        const bool nb = is_all_digits(tb);
        if (na && nb) {
            const uint64_t va = parse_u64_sat(ta);
            const uint64_t vb = parse_u64_sat(tb);
            if (va != vb) return va < vb ? -1 : 1;
        } else if (na != nb) {
            return na ? -1 : 1;
        } else {
            const int c = compare_alnum_token(ta, tb);
            if (c != 0) return c;
        }
    }
    if (pa.prerelease.size() != pb.prerelease.size()) {
        return pa.prerelease.size() < pb.prerelease.size() ? -1 : 1;
    }
    return 0;
}

}  // namespace openstation
