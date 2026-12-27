#pragma once

#include "config.hpp"
#include "assistant/speech_adapters.hpp"
#include "assistant/pc_endpoint.hpp"
#include <string>

namespace openstation::speech {

// Validate an HTTP /api/config "assistant" patch before from_json/commit so bad
// URLs, backends or header-breaking keys are rejected with 400 rather than saved.
inline bool validate_speech_patch(const json::Value* ast_patch, const AssistantConfig& after,
                                  std::string& err) {
    if (!ast_patch) return true;
    if (!ast_patch->is_obj()) { err = "assistant must be an object"; return false; }
    auto str_field = [&](const char* k, std::string& val, bool allow_blank) -> bool {
        const auto* v = ast_patch->get(k);
        if (!v) return true;
        if (!v->is_str()) { err = std::string(k) + " must be a string"; return false; }
        val = v->as_str();
        if (val.size() > 1024 || has_url_bad_chars(val)) { err = std::string(k) + " invalid"; return false; }
        if (!allow_blank && trim(val).empty()) { err = std::string(k) + " must not be blank"; return false; }
        return true;
    };
    auto check_backend = [&](const char* k, const std::string& b) -> bool {
        if (b != "stock" && b != "custom") { err = std::string(k) + " must be stock or custom"; return false; }
        const auto* v = ast_patch->get(k);
        if (v && (!v->is_str() || (v->as_str() != "stock" && v->as_str() != "custom"))) {
            err = std::string(k) + " must be stock or custom";
            return false;
        }
        return true;
    };
    if (!check_backend("sttBackend", after.stt_backend) || !check_backend("ttsBackend", after.tts_backend))
        return false;

    std::string tmp;
    if (!str_field("sttUrl", tmp, true)) return false;
    if (!str_field("ttsUrl", tmp, true)) return false;
    if (!str_field("ttsVoice", tmp, false)) return false;
    if (!str_field("ttsModel", tmp, false)) return false;
    if (!str_field("sttModel", tmp, false)) return false;

    const auto* stt_url_v = ast_patch->get("sttUrl");
    if ((stt_url_v && !after.stt_url.empty()) || after.stt_backend == "custom") {
        HttpBaseUrl hb;
        WsSttUrl wu;
        std::string uerr;
        const bool ok_url = !after.stt_url.empty() &&
            (validate_http_base(after.stt_url, hb, uerr) || validate_ws_stt_url(after.stt_url, wu, uerr));
        if (!ok_url) {
            err = "sttUrl must be a valid http(s) or ws(s) URL without credentials/fragment";
            return false;
        }
    }

    const auto* tts_url_v = ast_patch->get("ttsUrl");
    HttpBaseUrl tts_hb;
    std::string uerr;
    if (((tts_url_v && !after.tts_url.empty()) || after.tts_backend == "custom") &&
        (after.tts_url.empty() || !validate_http_base(after.tts_url, tts_hb, uerr))) {
        err = "ttsUrl must be a valid http(s) base URL for custom TTS";
        return false;
    }

    for (const char* k : {"sttApiKey", "ttsApiKey"}) {
        const auto* v = ast_patch->get(k);
        if (!v) continue;
        if (v->is_null()) continue; // explicit clear
        if (!v->is_str()) { err = std::string(k) + " must be a string or null"; return false; }
        const std::string s = v->as_str();
        if (trim(s).empty()) continue; // omitted/blank preserves
        if (!valid_api_key(s)) { err = std::string(k) + " has invalid characters"; return false; }
    }
    for (const char* k : {"sttApiKeyClear", "ttsApiKeyClear"}) {
        const auto* v = ast_patch->get(k);
        if (v && !v->is_bool()) { err = std::string(k) + " must be boolean"; return false; }
    }
    return true;
}

inline bool validate_pc_patch(const json::Value* ast_patch, const AssistantConfig& after, std::string& err) {
    (void)after;
    if (!ast_patch) return true;
    if (!ast_patch->is_obj()) { err = "assistant must be an object"; return false; }
    if (const auto* v = ast_patch->get("pcAddress")) {
        if (!v->is_str()) { err = "pcAddress must be a string"; return false; }
        const std::string s = v->as_str();
        if (!trim(s).empty()) {
            pc::PcOrigin o;
            std::string uerr;
            if (!pc::parse_pc_origin(s, o, uerr)) { err = "invalid pcAddress: " + uerr; return false; }
        }
    }
    if (const auto* v = ast_patch->get("pcToolsEnabled")) {
        if (!v->is_bool()) { err = "pcToolsEnabled must be boolean"; return false; }
    }
    if (const auto* v = ast_patch->get("pcApiKey")) {
        if (v->is_null()) return true;
        if (!v->is_str()) { err = "pcApiKey must be a string or null"; return false; }
        const std::string s = v->as_str();
        if (trim(s).empty()) return true;
        if (!pc::header_safe_key(s)) { err = "pcApiKey has invalid header characters"; return false; }
    }
    if (const auto* cl = ast_patch->get("pcApiKeyClear")) {
        if (!cl->is_bool()) { err = "pcApiKeyClear must be boolean"; return false; }
    }
    return true;
}

} // namespace openstation::speech
