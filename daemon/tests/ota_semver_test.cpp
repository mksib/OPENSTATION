#include "ota/semver_compare.hpp"

#include <cassert>
#include <cstdio>
#include <string>

namespace {

void expect_cmp(const std::string& a, const std::string& b, int expected) {
    const int got_ab = openstation::compare_semver(a, b);
    const int got_ba = openstation::compare_semver(b, a);
    if (got_ab != expected || got_ba != -expected) {
        std::fprintf(stderr,
                     "compare_semver mismatch: (%s, %s) = %d (expected %d), reverse = %d\n",
                     a.c_str(), b.c_str(), got_ab, expected, got_ba);
        assert(false);
    }
}

}  // namespace

int main() {
    using openstation::compare_semver;

    // Mixed alphanumeric prerelease tokens: numeric-aware run comparison.
    assert(compare_semver("2.0.43-test_10", "2.0.43-test_9") == 1);
    assert(compare_semver("2.0.43-test_9", "2.0.43-test_10") == -1);
    assert(compare_semver("2.0.43-test_9", "2.0.43-test_9") == 0);
    assert(compare_semver("2.0.43-test_9.1", "2.0.43-test_9") == 1);
    assert(compare_semver("2.0.43-test_9.1", "2.0.43-test_10") == -1);
    assert(compare_semver("2.0.43", "2.0.43-test_10") == 1);
    assert(compare_semver("2.0.44-test_1", "2.0.43-test_99") == 1);

    // Standard semver prerelease tokens preserved.
    expect_cmp("1.0.0-alpha.1", "1.0.0-alpha.1", 0);
    expect_cmp("1.0.0-alpha.2", "1.0.0-alpha.1", 1);
    expect_cmp("1.0.0-alpha.10", "1.0.0-alpha.9", 1);
    expect_cmp("1.0.0-alpha.beta", "1.0.0-alpha", 1);
    expect_cmp("1.0.0-beta.2", "1.0.0-beta.11", -1);
    expect_cmp("1.0.0-rc.1", "1.0.0-rc.1.0", -1);

    // Mixed all-digit vs non-digit prerelease tokens: numeric is older.
    expect_cmp("1.0.0-1", "1.0.0-alpha", -1);
    expect_cmp("1.0.0-alpha", "1.0.0-2", 1);
    expect_cmp("1.0.0-2", "1.0.0-10", -1);

    // Equal versions, v-prefix, short core, and +build stripping.
    expect_cmp("2.0.43", "2.0.43", 0);
    expect_cmp("v2.0.43", "2.0.43", 0);
    expect_cmp("2.0", "2.0.0", 0);
    expect_cmp("2.0.43-test_9.1+build.7", "2.0.43-test_9.1+other.1", 0);
    expect_cmp("2.0.43+build.2", "2.0.43+build.1", 0);

    // Differing cores and release vs prerelease.
    expect_cmp("2.1.0", "2.0.99", 1);
    expect_cmp("2.0.43", "2.1.0-test_1", -1);
    expect_cmp("2.0.43", "2.0.43-test_1", 1);
    expect_cmp("2.0.43-test_1", "2.0.43", -1);

    // Alphanumeric runs beyond the first token and multi-run tokens.
    expect_cmp("2.0.43-test_9.2", "2.0.43-test_9.1", 1);
    expect_cmp("2.0.43-rc1_build10", "2.0.43-rc1_build9", 1);
    expect_cmp("2.0.43-test_9a", "2.0.43-test_9b", -1);
    expect_cmp("2.0.43-test_9", "2.0.43-test_9a", -1);

    return 0;
}
