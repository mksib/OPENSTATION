#include "assistant/speech_adapters.hpp"
#include "assistant/speech_policy.hpp"
#include "config.hpp"
#include <assert.h>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <unistd.h>

using namespace openstation;

static json::Value parse(const std::string& s) {
    json::Value v;
    assert(json::Parser::parse(s, v));
    return v;
}

int main() {
    // URL normalization & rejection rules.
    speech::HttpBaseUrl hb;
    std::string err;
    for (auto u : {"http://192.168.1.5:8000", "http://192.168.1.5:8000/", "http://192.168.1.5:8000/v1",
                   "http://192.168.1.5:8000/v1/", "https://speech.example.com/openai/v1"}) {
        assert(speech::validate_http_base(u, hb, err));
    }
    assert(hb.base == "https://speech.example.com/openai");
    assert(hb.stt_endpoint() == "https://speech.example.com/openai/v1/audio/transcriptions");
    assert(hb.tts_endpoint() == "https://speech.example.com/openai/v1/audio/speech");
    assert(speech::validate_http_base("http://[::1]:9000/v1/", hb, err) && hb.base == "http://[::1]:9000");
    for (auto bad : {"http://user:pass@host:8000", "http://host:8000/#frag", "http://host:8000?x=1",
                     "ftp://host:8000", "http://host:0", "http://host:99999", "http://host:8000\r\nX-Inject:1",
                     "ws://host:8000/v1"}) {
        assert(!speech::validate_http_base(bad, hb, err));
    }

    // Deepgram WS URL enforcement keeps model/language, overrides encoding/interim params.
    speech::WsSttUrl wu;
    assert(speech::validate_ws_stt_url("wss://dg.example/listen?model=nova-3&language=ru&encoding=mulaw&channels=2", wu, err));
    assert(wu.tls && wu.path_query.find("model=nova-3") != std::string::npos);
    assert(wu.path_query.find("language=ru") != std::string::npos);
    assert(wu.path_query.find("encoding=linear16") != std::string::npos);
    assert(wu.path_query.find("encoding=mulaw") == std::string::npos);
    assert(wu.path_query.find("sample_rate=16000") != std::string::npos);
    assert(wu.path_query.find("channels=1") != std::string::npos && wu.path_query.find("channels=2") == std::string::npos);
    assert(wu.path_query.find("interim_results=true") != std::string::npos);
    assert(speech::validate_ws_stt_url("ws://127.0.0.1:19000", wu, err) && wu.path_query.rfind("/v1/listen?", 0) == 0);
    assert(!speech::validate_ws_stt_url("ws://u:p@host", wu, err));
    assert(!speech::validate_ws_stt_url("ws://host/#x", wu, err));

    // Header API key validation.
    assert(speech::valid_api_key("sk-abc_123"));
    assert(!speech::valid_api_key("bad\r\nkey") || !speech::valid_api_key("a\nb"));
    assert(!speech::valid_api_key("has space") && !speech::valid_api_key(""));
    assert(!speech::valid_api_key(std::string("abc\0def", 7)));

    // Sentence splitting UTF-8 safe and <=1300 bytes.
    std::string ru_long;
    for (int i = 0; i < 120; ++i) ru_long += "Привет ";
    auto parts = speech::split_tts_sentences("Первое предложение. Второе! " + ru_long, 1300);
    assert(parts.size() >= 3);
    assert(parts[0] == "Первое предложение.");
    assert(parts[1] == "Второе!");
    for (const auto& p : parts) assert(p.size() <= 1300 && !p.empty());
    auto no_dup = speech::split_tts_sentences("Версия 3.14 не делится. Не разбивай http://a.b тут!", 1300);
    assert(no_dup.size() == 2);

    // TTS PCM header validation rejects JSON/encoded audio.
    assert(speech::tts_pcm_headers_ok(200, "audio/pcm; rate=24000", "identity"));
    assert(speech::tts_pcm_headers_ok(200, "application/octet-stream", ""));
    assert(!speech::tts_pcm_headers_ok(200, "application/json", ""));
    assert(!speech::tts_pcm_headers_ok(200, "audio/mpeg", ""));
    assert(!speech::tts_pcm_headers_ok(200, "audio/wav", ""));
    assert(!speech::tts_pcm_headers_ok(200, "audio/pcm", "gzip"));
    assert(!speech::tts_pcm_headers_ok(401, "audio/pcm", ""));

    // Multipart + WAV + STT JSON text extraction.
    std::vector<int16_t> pcm{1, -1, 3200, -3200};
    auto wav = speech::make_pcm16_wav(pcm, 16000);
    assert(wav.size() == 44 + pcm.size() * 2);
    auto mp = speech::make_stt_multipart("osbound", wav);
    assert(mp.content_type == "multipart/form-data; boundary=osbound");
    assert(mp.body.find("name=\"file\"; filename=\"audio.wav\"") != std::string::npos);
    assert(mp.body.find("name=\"model\"\r\n\r\nwhisper-1") != std::string::npos);
    assert(speech::extract_stt_text(R"({"text":"  Привет мир "})") == "Привет мир");
    assert(speech::extract_stt_text(R"({"text":""})").empty());
    assert(speech::extract_stt_text("not json").empty());
    assert(speech::extract_stt_text(R"({"text":"   "})").empty());

    // Deepgram partial/final model and no-retry-on-cancel policy.
    std::string partial;
    std::vector<std::string> finals;
    auto m1 = speech::apply_deepgram_message(R"({"type":"Results","is_final":false,"channel":{"alternatives":[{"transcript":"при"}]}})", partial, finals);
    assert(m1 == speech::WsSttMsgEffect::PartialUpdated && partial == "при" && finals.empty());
    speech::apply_deepgram_message(R"({"type":"Results","is_final":false,"channel":{"alternatives":[{"transcript":"привет"}]}})", partial, finals);
    assert(partial == "привет" && finals.empty()); // replaced, not accumulated
    auto m2 = speech::apply_deepgram_message(R"({"type":"Results","is_final":true,"channel":{"alternatives":[{"transcript":"привет"}]}})", partial, finals);
    assert(m2 == speech::WsSttMsgEffect::FinalAdded && partial.empty() && finals.size() == 1);
    speech::apply_deepgram_message(R"({"type":"Results","is_final":true,"channel":{"alternatives":[{"transcript":"привет"}]}})", partial, finals);
    assert(finals.size() == 1); // distinct segments only
    assert(speech::deepgram_final_transcript(finals, "") == "привет");
    assert(speech::custom_stt_allow_fallback(true, false));
    assert(!speech::custom_stt_allow_fallback(false, false)); // silence never retried
    assert(!speech::custom_stt_allow_fallback(true, true));  // cancel never retried

    // Config secret masking, persistence, clear/origin/keepSecrets behavior.
    DaemonConfig c;
    c.path = "/tmp/os_speech_cfg_" + std::to_string(::getpid()) + ".json";
    c.from_json(parse(R"({"assistant":{"sttBackend":"custom","sttUrl":"http://10.0.0.5:8000/v1","ttsBackend":"custom","ttsUrl":"http://10.0.0.6:9000","sttApiKey":"STT_SECRET_CANARY","ttsApiKey":"TTS_SECRET_CANARY"}})"));
    c.sanitize_and_validate();
    assert(c.assistant.stt_api_key == "STT_SECRET_CANARY" && c.assistant.tts_api_key == "TTS_SECRET_CANARY");
    auto pub = c.to_json();
    assert(pub.dump(-1).find("CANARY") == std::string::npos);
    assert(pub["assistant"]["sttApiKeySet"].as_bool() && pub["assistant"]["ttsApiKeySet"].as_bool());
    assert(c.save());
    std::string raw_file;
    { std::ifstream in(c.path); raw_file.assign(std::istreambuf_iterator<char>(in), {}); }
    assert(raw_file.find("STT_SECRET_CANARY") != std::string::npos);

    DaemonConfig loaded;
    loaded.path = c.path;
    assert(loaded.load());
    assert(loaded.assistant.stt_api_key == "STT_SECRET_CANARY" && loaded.assistant.tts_api_key == "TTS_SECRET_CANARY");

    // Omitted/blank preserves; same-origin URL trailing /v1 change preserves; origin change clears unless replaced.
    loaded.from_json(parse(R"({"assistant":{"sttUrl":"http://10.0.0.5:8000/","sttApiKey":""}})"));
    assert(loaded.assistant.stt_api_key == "STT_SECRET_CANARY");
    loaded.from_json(parse(R"({"assistant":{"sttUrl":"http://10.0.0.99:8000"}})"));
    assert(loaded.assistant.stt_api_key.empty() && !loaded.assistant.tts_api_key.empty());
    loaded.from_json(parse(R"({"assistant":{"sttUrl":"http://10.0.0.8:8000","sttApiKey":"STT_NEW"}})"));
    assert(loaded.assistant.stt_api_key == "STT_NEW");
    loaded.from_json(parse(R"({"assistant":{"sttApiKey":null,"ttsApiKeyClear":true}})"));
    assert(loaded.assistant.stt_api_key.empty() && loaded.assistant.tts_api_key.empty());

    // Patch validator rejects bad updates and accepts valid stock/custom updates (post-merge).
    auto check_patch = [&](const char* body, bool want_ok) {
        json::Value full = parse(std::string(R"({"assistant":)") + body + "}");
        const auto* ast_v = full.get("assistant");
        DaemonConfig after = loaded;
        after.from_json(full);
        std::string verr;
        const bool ok = speech::validate_speech_patch(ast_v, after.assistant, verr);
        if (ok != want_ok) std::cerr << "patch " << body << " got err=" << verr << "\n";
        assert(ok == want_ok);
    };
    check_patch(R"({"sttBackend":"custom","sttUrl":"http://user@host:8000"})", false);
    check_patch(R"({"sttBackend":"custom"})", true); // existing valid sttUrl is kept
    check_patch(R"({"ttsBackend":"custom","ttsUrl":"https://tts.local/v1"})", true);
    check_patch(R"({"sttApiKey":"bad\nkey"})", false);
    check_patch(R"({"sttApiKey":null})", true);

    // Custom STT/TTS route policy: allowed on ordinary pc and cloud (custom API) routes, not service or Live.
    assert(speech::custom_speech_route_allowed("pc", false));
    assert(speech::custom_speech_route_allowed("cloud", false));
    assert(!speech::custom_speech_route_allowed("cloud", true));
    assert(!speech::custom_speech_route_allowed("live", false));
    assert(!speech::custom_speech_route_allowed("wyoming", false));

    // Patch validator accepts custom STT/TTS selection when cloud routing is active (URLs validated).
    {
        json::Value cloud_full = parse(R"({"assistant":{"routing":"cloud","sttBackend":"custom","sttUrl":"http://192.168.1.20:8000/v1","ttsBackend":"custom","ttsUrl":"http://192.168.1.20:8000/v1"}})");
        DaemonConfig after = loaded;
        after.assistant.routing = "cloud";
        after.from_json(cloud_full);
        std::string verr;
        assert(speech::validate_speech_patch(cloud_full.get("assistant"), after.assistant, verr));
        json::Value bad_full = parse(R"({"assistant":{"sttBackend":"custom","sttUrl":""}})");
        after.from_json(bad_full);
        assert(!speech::validate_speech_patch(bad_full.get("assistant"), after.assistant, verr));
    }

    // Fish Audio native TTS URL normalization, body schema and model list.
    {
        speech::HttpBaseUrl fu;
        assert(speech::validate_http_base("https://api.fish.audio/v1/tts", fu, err));
        assert(fu.fish_tts && fu.tts_endpoint() == "https://api.fish.audio/v1/tts");
        assert(speech::validate_http_base("https://api.fish.audio/v1", fu, err));
        assert(fu.fish_tts && fu.tts_endpoint() == "https://api.fish.audio/v1/tts");
        assert(speech::validate_http_base("https://api.fish.audio", fu, err));
        assert(fu.fish_tts && fu.tts_endpoint() == "https://api.fish.audio/v1/tts");
        assert(speech::validate_http_base("http://192.168.1.20:8080/v1/tts", fu, err));
        assert(fu.fish_tts && fu.tts_endpoint() == "http://192.168.1.20:8080/v1/tts");

        auto fb = speech::make_tts_request_body("Привет", "s3-pro", "933563129e564b19a115bedd57b7406a", true);
        assert(fb.get("text") && fb.get("text")->as_str() == "Привет");
        assert(fb.get("reference_id") && fb.get("reference_id")->as_str() == "933563129e564b19a115bedd57b7406a");
        assert(fb.get("format") && fb.get("format")->as_str() == "pcm");
        assert(fb.get("sample_rate") && fb.get("sample_rate")->as_int() == 24000);
        assert(!fb.get("input") && !fb.get("voice") && !fb.get("response_format") && !fb.get("model"));

        speech::HttpBaseUrl ou;
        assert(speech::validate_http_base("http://192.168.1.20:8000/v1", ou, err));
        assert(!ou.fish_tts && ou.tts_endpoint() == "http://192.168.1.20:8000/v1/audio/speech");
        auto ob = speech::make_tts_request_body("Привет", "tts-1", "alloy", false);
        assert(ob.get("input") && ob.get("response_format") && !ob.get("text") && !ob.get("sample_rate"));

        const auto fm = speech::fish_tts_models();
        assert(!fm.empty() && fm.front() == "s3-pro");
    }

    // STT models list URL derivation and custom STT model field.
    assert(speech::stt_models_url_for("http://192.168.1.20:8000/v1") == "http://192.168.1.20:8000/v1/models");
    assert(speech::stt_models_url_for("ws://192.168.1.20:8080/v1/listen") == "http://192.168.1.20:8080/v1/models");
    assert(speech::stt_models_url_for("ftp://bad").empty());
    {
        const std::vector<int16_t> pcm16(1600, 0);
        const auto wav = speech::make_pcm16_wav(pcm16, 16000);
        auto mp2 = speech::make_stt_multipart("bnd", wav, "large-v3");
        assert(mp2.body.find("name=\"model\"\r\n\r\nlarge-v3") != std::string::npos);
    }
    check_patch(R"({"sttModel":"large-v3"})", true);
    check_patch(R"({"sttModel":""})", false);

    assert(speech::kTtsIdleTimeoutMs == 45000);
    assert(speech::kFishTtsIdleTimeoutMs == 180000);
    {
        auto hex_of = [](const std::string& b) {
            const char* hx = "0123456789abcdef";
            std::string o;
            for (unsigned char c : b) { o.push_back(hx[c >> 4]); o.push_back(hx[c & 15]); }
            return o;
        };
        // Reference hex generated with Python msgpack 1.1.2 packb(use_bin_type=True).
        assert(hex_of(speech::pack_fish_tts_msgpack("Привет", "voice123", 24000)) ==
               "84a474657874acd09fd180d0b8d0b2d0b5d182ac7265666572656e63655f6964a8766f696365313233a6666f726d6174a370636dab73616d706c655f72617465cd5dc0");
        const std::string long_mp = speech::pack_fish_tts_msgpack(std::string(300, 'x'), "", 24000);
        assert(hex_of(long_mp).substr(0, 18) == "83a474657874da012c");
        assert(hex_of(long_mp).size() == (335 * 2));
    }

    {
        speech::HttpBaseUrl eu;
        std::string eerr;
        assert(speech::validate_http_base("https://api.elevenlabs.io", eu, eerr));
        assert(eu.elevenlabs_tts && !eu.fish_tts);
        assert(eu.elevenlabs_root == "https://api.elevenlabs.io/v1");
        assert(eu.elevenlabs_tts_endpoint("21m00Tcm4TlvDq8ikWAM") ==
               "https://api.elevenlabs.io/v1/text-to-speech/21m00Tcm4TlvDq8ikWAM/stream?output_format=pcm_24000");
        assert(eu.elevenlabs_models_endpoint() == "https://api.elevenlabs.io/v1/models");
        assert(eu.elevenlabs_voices_endpoint() == "https://api.elevenlabs.io/v1/voices");
        assert(eu.elevenlabs_tts_endpoint("").empty());
        assert(eu.elevenlabs_tts_endpoint("../bad").empty());

        speech::HttpBaseUrl eu2;
        assert(speech::validate_http_base("https://api.elevenlabs.io/v1/text-to-speech/abc123DEF/stream", eu2, eerr));
        assert(eu2.elevenlabs_tts && eu2.elevenlabs_url_voice == "abc123DEF");
        assert(eu2.elevenlabs_tts_endpoint("other") ==
               "https://api.elevenlabs.io/v1/text-to-speech/abc123DEF/stream?output_format=pcm_24000");

        auto eb = speech::make_elevenlabs_tts_body("Привет", "");
        assert(eb.get("text") && eb.get("text")->as_str() == "Привет");
        assert(eb.get("model_id") && eb.get("model_id")->as_str() == "eleven_multilingual_v2");
        auto eb2 = speech::make_elevenlabs_tts_body("Hi", "eleven_flash_v2_5");
        assert(eb2.get("model_id")->as_str() == "eleven_flash_v2_5");
    }

    ::unlink(c.path.c_str());
    std::cout << "speech_adapters_test OK\n";
    return 0;
}
