#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

namespace openstation {

// Completed user/assistant text turn pairs for a single route_turn session (no tool messages).
struct SessionTurnPair {
    std::string user;
    std::string assistant;
};

using SessionPairList = std::vector<SessionTurnPair>;
constexpr size_t kSessionPairMaxBytes = 16 * 1024;

inline void evict_oldest_pairs(SessionPairList& pairs, size_t max_bytes = kSessionPairMaxBytes) {
    pairs.erase(
        std::remove_if(pairs.begin(), pairs.end(), [](const SessionTurnPair& p) {
            return p.user.empty() || p.assistant.empty();
        }), pairs.end());
    size_t total = 0;
    for (const auto& p : pairs) total += p.user.size() + p.assistant.size();
    while (!pairs.empty() && total > max_bytes) {
        total -= pairs.front().user.size() + pairs.front().assistant.size();
        pairs.erase(pairs.begin()); // evict oldest whole pair only, never partial messages
    }
}

inline void append_completed_pair(SessionPairList& pairs, const std::string& user, const std::string& assistant,
                                  size_t max_bytes = kSessionPairMaxBytes) {
    const auto nonspace = [](const std::string& s) {
        return s.find_first_not_of(" \t\r\n") != std::string::npos;
    };
    if (!nonspace(user) || !nonspace(assistant)) return;
    if (!pairs.empty() && pairs.back().user == user && pairs.back().assistant == assistant) return; // no duplicates
    pairs.push_back({user, assistant});
    evict_oldest_pairs(pairs, max_bytes);
}

} // namespace openstation
