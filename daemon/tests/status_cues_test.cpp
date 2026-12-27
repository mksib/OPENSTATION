#include "assistant/status_cues.hpp"
#include "assistant/status_cue_assets.hpp"
#include "config.hpp"
#include "utils/json_min.hpp"

#include <atomic>
#include <cassert>
#include <iostream>
#include <set>
#include <string>
#include <vector>

using namespace openstation;

int main() {
    // 1. SSE assembly: keepalives ignored, first meaningful delta detection, reasoning/content, indexed tools.
    {
        SseChatAssembler a;
        const std::string part1 = ": keepalive\r\n\r\ndata: {\"id\":\"x\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\"}}]}\r\n\r\n";
        const std::string part2 = "data: {\"id\":\"x\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"\"}}]}\n\n";
        const std::string all = part1 + part2;
        for (size_t i = 0; i < all.size(); ++i) assert(a.feed(&all[i], 1)); // byte-by-byte
        assert(a.saw_sse() && !a.meaningful() && !a.done());

        const std::string p3 = "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"При\"}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"reasoning\":\"думаю\"}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":1,\"id\":\"c2\",\"type\":\"function\",\"function\":{\"name\":\"fetch_\",\"arguments\":\"{\\\"u\"}}]}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"c1\",\"function\":{\"name\":\"web_search\",\"arguments\":\"{\\\"query\\\":\"}}]}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"\\\"hi\\\"}\"}},{\"index\":1,\"function\":{\"name\":\"url\",\"arguments\":\"rl\\\":\\\"https://e\\\"}\"}}]}}]}\n\n"
            "data: [DONE]\n\n";
        const auto tool_offset = p3.find("data:", p3.find("reasoning"));
        assert(tool_offset != std::string::npos && a.feed(p3.data(), tool_offset));
        assert(a.speech_text() && *a.speech_text() == "При");
        assert(a.feed(p3.data() + tool_offset, p3.size() - tool_offset));
        a.finish();
        assert(a.done() && a.meaningful() && !a.speech_text());
        auto resp = a.to_chat_response();
        auto dumped = resp.dump(-1);
        json::Value parsed;
        assert(json::Parser::parse(dumped, parsed));
        const auto* msg = parsed.get("choices")->arr_val[0].get("message");
        assert(msg->get("content")->as_str() == "При");
        const auto* tcs = msg->get("tool_calls");
        assert(tcs && tcs->is_arr() && tcs->arr_val.size() == 2);
        // Sorted by index: index 0 first (c1 web_search), index 1 second (c2 fetch_url).
        assert(tcs->arr_val[0].get("id")->as_str() == "c1");
        assert(tcs->arr_val[0].get("function")->get("name")->as_str() == "web_search");
        assert(tcs->arr_val[0].get("function")->get("arguments")->as_str() == "{\"query\":\"hi\"}");
        assert(tcs->arr_val[1].get("id")->as_str() == "c2");
        assert(tcs->arr_val[1].get("function")->get("name")->as_str() == "fetch_url");
        assert(tcs->arr_val[1].get("function")->get("arguments")->as_str() == "{\"url\":\"https://e\"}");
        assert(json::Parser::parse(tcs->arr_val[0].get("function")->get("arguments")->as_str(), parsed));
        (void)dumped;
    }

    // Plain JSON meaningful message predicate.
    {
        json::Value v;
        assert(json::Parser::parse("{\"role\":\"assistant\",\"content\":\"ок\"}", v) && SseChatAssembler::message_meaningful(v));
        assert(json::Parser::parse("{\"role\":\"assistant\",\"content\":\"\"}", v) && !SseChatAssembler::message_meaningful(v));
        assert(json::Parser::parse("{\"role\":\"assistant\",\"tool_calls\":[{\"id\":\"1\"}]}", v) && SseChatAssembler::message_meaningful(v));
    }

    assert(is_unsupported_stream_rejection(400, "{\"error\":\"stream is not supported\"}"));
    assert(is_unsupported_stream_rejection(422, "Streaming mode disabled"));
    assert(!is_unsupported_stream_rejection(400, "tools are not supported"));
    assert(!is_unsupported_stream_rejection(401, "stream unauthorized"));
    assert(!is_unsupported_stream_rejection(200, "stream"));

    // 1b. Live reply handoff guards: interruption truth table, final-only priming, no replay.
    {
        using HR = LiveReplyHandoff;
        assert(!HR::interrupted(false, true, false, false));
        assert(HR::interrupted(true, true, false, false));   // abort
        assert(HR::interrupted(false, false, false, false)); // !running
        assert(HR::interrupted(false, true, true, false));   // mic muted
        assert(HR::interrupted(false, true, false, true));   // Listening state

        assert(!HR::deliverable_final(""));
        assert(!HR::deliverable_final(" \t\r\n\v\f"));
        assert(HR::deliverable_final(" Готово. "));

        // No SSE offered -> verified final primes Fish exactly once (no replay on repeat).
        {
            HR h;
            int offers = 0;
            std::string last;
            auto offer = [&](const std::string& s) { ++offers; last = s; };
            assert(!h.prime_final("", false, offer));
            assert(!h.prime_final("   ", false, offer));
            assert(!h.prime_final("Финальный ответ", true, offer)); // interrupted chat
            assert(offers == 0 && !h.sse_offered);
            assert(h.prime_final("Финальный ответ", false, offer));
            assert(offers == 1 && last == "Финальный ответ" && h.sse_offered);
            assert(!h.prime_final("Финальный ответ", false, offer));
            assert(offers == 1);
        }
        // SSE already offered deltas -> final answer does not re-prime/replay.
        {
            HR h;
            h.sse_offered = true;
            int offers = 0;
            assert(!h.prime_final("Полный ответ", false, [&](const std::string&) { ++offers; }));
            assert(offers == 0);
        }
    }

    // 2. Fake clock/output scheduler tests (manual tick, no worker thread).
    struct FakeRig {
        int64_t now = 1000;
        std::vector<uint64_t> played;
        std::set<uint64_t> playing_set;
        int clear_calls = 0;
        std::atomic<bool> aborted{false};
        StatusCueScheduler::Callbacks cb() {
            StatusCueScheduler::Callbacks c;
            c.play = [this](const int16_t*, size_t, int rate, uint64_t tkt) {
                assert(rate == cue_assets::kThinkingCueSampleRate);
                played.push_back(tkt);
                playing_set.insert(tkt);
            };
            c.clear_playback = [this]() {
                // Ticket-specific fake: only our active cue tickets exist in playing_set here.
                ++clear_calls;
                for (uint64_t t : played) playing_set.erase(t);
            };
            c.is_playing = [this](uint64_t t) { return playing_set.count(t) > 0; };
            c.is_aborted = [this]() { return aborted.load(); };
            c.now_ms = [this]() { return now; };
            return c;
        }
    };

    const uint64_t base = 0x5800000000000000ULL;
    // Thinking at 2s only while still awaiting first token; armed once.
    {
        FakeRig r;
        StatusCueScheduler s(r.cb(), base, false);
        s.arm_thinking();
        s.arm_thinking(); // idempotent arm
        r.now += 1999; s.tick();
        assert(r.played.empty());
        r.now += 1; s.tick();
        assert(r.played.size() == 1 && r.played[0] == base + 1);
        // Reply priority: stops active cue and confirms silence, late cancel cannot clear replies.
        s.stop_for_reply_or_capture();
        assert(r.clear_calls == 1 && r.playing_set.empty());
        r.playing_set.insert(0x1234); // a subsequent reply ticket is playing (not in `played`)
        s.stop_for_reply_or_capture();
        s.cancel();
        assert(r.clear_calls == 1 && r.playing_set.count(0x1234) == 1);
        s.tick();
        assert(r.played.size() == 1);
    }
    // First token before 2s disarms thinking.
    {
        FakeRig r;
        StatusCueScheduler s(r.cb(), base, false);
        s.arm_thinking();
        r.now += 800; s.note_first_token();
        r.now += 5000; s.tick();
        assert(r.played.empty());
    }
    // Search dispatch: immediate, once per turn, suppresses thinking; never waits for playback.
    {
        FakeRig r;
        StatusCueScheduler s(r.cb(), base, false);
        s.arm_thinking();
        r.now += 500;
        {
            TurnCueThreadScope scope(&s);
            StatusCueScheduler::notify_thread_search();
        }
        assert(r.played.size() == 1 && r.played[0] == base + 2);
        assert(r.playing_set.count(base + 2) == 1); // still playing while tool starts -> non-blocking
        StatusCueScheduler::notify_thread_search(); // outside scope -> ignored
        TurnCueThreadScope scope2(&s);
        StatusCueScheduler::notify_thread_search(); // second search in turn -> consumed once
        assert(r.played.size() == 1);
        r.now += 10000; s.tick();
        assert(r.played.size() == 1); // thinking suppressed
        s.stop_for_reply_or_capture();
        assert(r.playing_set.empty());
    }
    // Search while another cue active: skip cue, still suppress thinking & consume once.
    {
        FakeRig r;
        StatusCueScheduler s(r.cb(), base, false);
        s.arm_thinking();
        r.now += 2000; s.tick(); // thinking cue starts and stays active (not drained)
        assert(r.played.size() == 1 && r.playing_set.count(base + 1));
        s.on_search_dispatch();
        assert(r.played.size() == 1); // searching skipped because another cue active
        s.on_search_dispatch();
        assert(r.played.size() == 1);
        s.cancel();
    }
    // Abort cancels active cue on tick/cancel.
    {
        FakeRig r;
        StatusCueScheduler s(r.cb(), base, false);
        s.arm_thinking();
        r.now += 2000; s.tick();
        r.aborted = true;
        s.tick();
        s.cancel();
        assert(r.clear_calls == 1 && r.playing_set.empty());
    }

    // 3. Threaded worker smoke test with real clock (cancellable, joined promptly).
    {
        auto real_ms = []() {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
        };
        std::atomic<int> plays{0};
        std::atomic<uint64_t> active{0};
        StatusCueScheduler::Callbacks c;
        c.play = [&](const int16_t*, size_t, int, uint64_t tkt) { ++plays; active.store(tkt); };
        c.clear_playback = [&]() { active.store(0); };
        c.is_playing = [&](uint64_t t) { return active.load() == t; };
        c.is_aborted = [&]() { return false; };
        c.now_ms = real_ms;
        {
            StatusCueScheduler s(c, base, true);
            s.arm_thinking();
            const int64_t t0 = real_ms();
            while (plays.load() == 0 && real_ms() - t0 < 4000) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            assert(plays.load() == 1);
            s.note_first_token();
            s.stop_for_reply_or_capture();
            assert(active.load() == 0);
        } // destructor join must not hang
    }

    // 4. Config default and round-trip.
    {
        DaemonConfig dc;
        assert(!dc.assistant.status_voiceovers_enabled);
        auto j = json::Value::make_obj();
        j["statusVoiceoversEnabled"] = json::Value::make_bool(true);
        json::Value root = json::Value::make_obj();
        root["assistant"] = j;
        dc.from_json(root);
        assert(dc.assistant.status_voiceovers_enabled);
        assert(dc.to_json()["assistant"].get("statusVoiceoversEnabled")->as_bool());
    }

    std::cout << "status_cues_test OK\n";
    return 0;
}
