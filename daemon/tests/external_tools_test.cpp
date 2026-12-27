#include "assistant/external_tools.hpp"
#include "config.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

using namespace openstation;

static int g_failures = 0;

#define CHECK(cond) do { \
    if (!(cond)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); ++g_failures; } \
} while (0)

static json::Value parse_obj(const std::string& s) {
    json::Value v;
    json::Parser::parse(s, v);
    return v;
}

static json::Value make_allow(const std::vector<std::string>& names) {
    json::Value a = json::Value::make_arr();
    for (const auto& n : names) a.push(json::Value::make_str(n));
    return a;
}

static int gate(const std::string& body, const json::Value& allow, std::string* name = nullptr,
                json::Value* args = nullptr) {
    auto builtin = [](const std::string& n) {
        static const std::set<std::string> known = {
            "set_volume", "get_device_status", "set_eq_preset", "music_control", "manage_timer",
            "set_led_ring", "set_led_screen", "show_screen_banner",
            "shell_exec", "adb_shell", "run_agent", "web_search", "fetch_url", "play_music_url",
        };
        return known.count(n) > 0;
    };
    auto plugin = [](const std::string& n) { return n == "zigbee_control" || n == "my_plugin_tool"; };
    std::string nm, err;
    json::Value a = json::Value::make_obj();
    int st = evaluate_external_tool_request(body, false, allow, builtin, plugin, nm, a, err);
    if (name) *name = nm;
    if (args) *args = a;
    return st;
}

static std::string req_json(const std::string& name, const std::string& args_json) {
    return "{\"name\":\"" + name + "\",\"arguments\":" + args_json + "}";
}

int main() {
    const json::Value default_allow = make_allow(default_http_tool_allowlist());
    const json::Value empty_allow = json::Value::make_arr();

    // Default config allowlist is exact 5 names; to_json/from_json round-trip and persistence.
    {
        DaemonConfig c;
        CHECK(c.assistant.http_tool_allowlist == default_http_tool_allowlist());
        const auto ser = c.to_json();
        const auto* aj = ser.get("assistant")->get("httpToolAllowlist");
        CHECK(aj && aj->is_arr() && aj->arr_val.size() == 5);

        DaemonConfig c2;
        c2.from_json(parse_obj("{\"assistant\":{\"httpToolAllowlist\":[\"set_led_ring\"]}}"));
        CHECK(c2.assistant.http_tool_allowlist.size() == 1 && c2.assistant.http_tool_allowlist[0] == "set_led_ring");

        // Invalid stored policy fails closed to [] (disabled), never back to defaults.
        DaemonConfig c3;
        c3.from_json(parse_obj("{\"assistant\":{\"httpToolAllowlist\":[\"shell_exec\"]}}"));
        CHECK(c3.assistant.http_tool_allowlist.empty());
        DaemonConfig c4;
        c4.from_json(parse_obj("{\"assistant\":{\"httpToolAllowlist\":\"set_volume\"}}"));
        CHECK(c4.assistant.http_tool_allowlist.empty());
        DaemonConfig c5;
        c5.from_json(parse_obj("{\"assistant\":{\"httpToolAllowlist\":[\"set_volume\",123]}}"));
        CHECK(c5.assistant.http_tool_allowlist.empty());

        // Omitted key preserves explicit saved values (patch merge); unrelated field still applies.
        c2.from_json(parse_obj("{\"assistant\":{\"followUpSec\":9}}"));
        CHECK(c2.assistant.follow_up_sec == 9);
        CHECK(c2.assistant.http_tool_allowlist.size() == 1 && c2.assistant.http_tool_allowlist[0] == "set_led_ring");
    }

    // Patch validation (HTTP 400 on invalid updates; LED names only by explicit opt-in).
    {
        std::string err;
        CHECK(validate_http_tools_patch(parse_obj("{\"httpToolAllowlist\":[]}"), err));
        CHECK(!validate_http_tools_patch(parse_obj("{\"httpToolAllowlist\":[\"shell_exec\"]}"), err));
        CHECK(!validate_http_tools_patch(parse_obj("{\"httpToolAllowlist\":[\"*\"]}"), err));
        CHECK(!validate_http_tools_patch(parse_obj("{\"httpToolAllowlist\":[\"run_agent\"]}"), err));
        CHECK(!validate_http_tools_patch(parse_obj("{\"httpToolAllowlist\":[42]}"), err));
        CHECK(!validate_http_tools_patch(parse_obj("{\"httpToolAllowlist\":\"set_volume\"}"), err));
        CHECK(validate_http_tools_patch(parse_obj("{\"httpToolAllowlist\":[\"set_led_ring\",\"show_screen_banner\"]}"), err));
    }

    // Malformed bodies -> 400.
    CHECK(gate("", default_allow) == 400);
    CHECK(gate("not json", default_allow) == 400);
    CHECK(gate("[]", default_allow) == 400);
    CHECK(gate("{\"name\":\"set_volume\"}", default_allow) == 400);
    CHECK(gate("{\"name\":\"\",\"arguments\":{}}", default_allow) == 400);
    CHECK(gate("{\"name\":\"set_volume\",\"arguments\":[]}", default_allow) == 400);
    CHECK(gate(req_json("set_volume", "{\"percent\":50}") + std::string(16384, ' ') + "x", default_allow) == 400);
    {
        std::string big = req_json("set_volume", "{\"percent\":50}");
        big += std::string(kExternalToolMaxBodyBytes - big.size(), ' '); // exact 16384 bytes
        CHECK(big.size() == 16384 && gate(big, default_allow) == 0);
        big += ' ';
        CHECK(big.size() == 16385 && gate(big, default_allow) == 400);
    }

    // Status taxonomy: unknown -> 404 before policy; known forbidden / LED without opt-in / plugins -> 403.
    CHECK(gate(req_json("no_such_tool_xyz", "{}"), default_allow) == 404);
    CHECK(gate(req_json("shell_exec", "{\"command\":\"id\"}"), default_allow) == 403);
    CHECK(gate(req_json("shell_exec", "{\"command\":\"id\"}"), make_allow({"shell_exec"})) == 403); // invalid policy fails closed
    CHECK(gate(req_json("run_agent", "{\"task\":\"x\"}"), default_allow) == 403);
    CHECK(gate(req_json("web_search", "{\"query\":\"x\"}"), default_allow) == 403);
    CHECK(gate(req_json("zigbee_control", "{\"device\":\"a\"}"), default_allow) == 403);
    CHECK(gate(req_json("set_led_ring", "{\"mode\":\"solid\"}"), default_allow) == 403);
    CHECK(gate(req_json("set_led_ring", "{\"mode\":\"solid\"}"), empty_allow) == 403); // empty disables
    CHECK(gate(req_json("set_volume", "{\"percent\":40}"), make_allow({"shell_exec"})) == 403); // invalid stored policy fails closed

    // Argument policy: set_volume, get_device_status, set_eq_preset.
    {
        json::Value out;
        std::string nm;
        CHECK(gate(req_json("set_volume", "{\"percent\":50,\"target\":\"woofer\"}"), default_allow, &nm, &out) == 0);
        CHECK(out.get("target") && out.get("target")->as_str() == "woofer");
        CHECK(gate(req_json("set_volume", "{\"percent\":150}"), default_allow) == 403);
        CHECK(gate(req_json("set_volume", "{\"direction\":\"up\",\"steps\":20}"), default_allow) == 403);
        CHECK(gate(req_json("set_volume", "{\"direction\":\"up\"}"), default_allow) == 0);
        CHECK(gate(req_json("set_volume", "{\"deltaPercent\":-10}"), default_allow) == 403);
        CHECK(gate(req_json("set_volume", "{\"percent\":50,\"direction\":\"up\"}"), default_allow) == 403);
        CHECK(gate(req_json("set_volume", "{\"percent\":1.5}"), default_allow) == 403);
        // Assistant-control flags ignored (stripped), internal flags rejected.
        CHECK(gate(req_json("set_volume", "{\"percent\":40,\"stopSession\":true,\"silent\":true}"), default_allow, &nm, &out) == 0);
        CHECK(out.get("stopSession") == nullptr && out.get("silent") == nullptr);
        CHECK(gate(req_json("set_volume", "{\"percent\":40,\"__alertKind\":\"alarm\"}"), default_allow) == 403);

        CHECK(gate(req_json("get_device_status", "{}"), default_allow) == 0);
        CHECK(gate(req_json("get_device_status", "{\"verbose\":true}"), default_allow) == 403);

        CHECK(gate(req_json("set_eq_preset", "{\"preset\":\"bass_boost\"}"), default_allow) == 0);
        CHECK(gate(req_json("set_eq_preset", "{\"bands_csv\":\"1,-2,0,3\"}"), default_allow) == 0);
        CHECK(gate(req_json("set_eq_preset", "{\"bands_csv\":\"1,20\"}"), default_allow) == 403);
        CHECK(gate(req_json("set_eq_preset", "{\"loopback\":true}"), default_allow) == 403);
        CHECK(gate(req_json("set_eq_preset", "{\"preset\":\"nope\"}"), default_allow) == 403);
    }

    // Music: transport/seek only; URLs, service/provider routing, queries, internal fields forbidden.
    CHECK(gate(req_json("music_control", "{\"action\":\"next\"}"), default_allow) == 0);
    CHECK(gate(req_json("music_control", "{\"action\":\"seek\",\"seconds\":30,\"mode\":\"relative\"}"), default_allow) == 0);
    CHECK(gate(req_json("music_control", "{\"action\":\"seek\",\"position_sec\":0,\"mode\":\"absolute\"}"), default_allow) == 0);
    CHECK(gate(req_json("music_control", "{\"action\":\"seek\",\"position_sec\":10,\"seconds\":5}"), default_allow) == 403);
    CHECK(gate(req_json("music_control", "{\"action\":\"seek\",\"seconds\":0,\"mode\":\"relative\"}"), default_allow) == 403);
    CHECK(gate(req_json("music_control", "{\"action\":\"seek\",\"position_sec\":-5}"), default_allow) == 403);
    CHECK(gate(req_json("music_control", "{\"action\":\"play_url\",\"url\":\"http://evil\"}"), default_allow) == 403);
    CHECK(gate(req_json("music_control", "{\"action\":\"play\",\"url\":\"http://evil\"}"), default_allow) == 403);
    CHECK(gate(req_json("music_control", "{\"action\":\"play\",\"service\":\"yandex\"}"), default_allow) == 403);
    CHECK(gate(req_json("music_control", "{\"action\":\"play\",\"provider\":\"spotify\"}"), default_allow) == 403);
    CHECK(gate(req_json("music_control", "{\"action\":\"search_and_play\",\"query\":\"x\"}"), default_allow) == 403);
    CHECK(gate(req_json("music_control", "{\"action\":\"next\",\"fromUi\":true}"), default_allow) == 403);

    // Timers: set/list/cancel/stop ordinary only; force timer-only targets & alert mode; exclude plugin/special.
    {
        json::Value out;
        CHECK(gate(req_json("manage_timer", "{\"action\":\"set\",\"seconds\":30,\"label\":\"выключи станцию\",\"mode\":\"sleep\"}"), default_allow) == 403);
        CHECK(gate(req_json("manage_timer", "{\"action\":\"set\",\"seconds\":30,\"plugin_action\":\"p:a\"}"), default_allow) == 403);
        CHECK(gate(req_json("manage_timer", "{\"action\":\"set\",\"minutes\":2000}"), default_allow) == 403);
        CHECK(gate(req_json("manage_timer", "{\"action\":\"set\",\"at_time\":\"25:00\"}"), default_allow) == 403);
        CHECK(gate(req_json("manage_timer", "{\"action\":\"set\",\"seconds\":30,\"label\":\"выключи станцию\"}"), default_allow, nullptr, &out) == 0);
        CHECK(out.get("mode") && out.get("mode")->as_str() == "alert");
        CHECK(gate(req_json("manage_timer", "{\"action\":\"list\"}"), default_allow) == 0);
        CHECK(gate(req_json("manage_timer", "{}"), default_allow) == 0);
        CHECK(gate(req_json("manage_timer", "{\"action\":\"cancel\",\"target\":\"morning\",\"__alertKind\":\"alarm\"}"), default_allow) == 403);
        CHECK(gate(req_json("manage_timer", "{\"action\":\"cancel\",\"target\":\"15:00\"}"), default_allow, nullptr, &out) == 0);
        CHECK(out.get("__alertKind") && out.get("__alertKind")->as_str() == "timer");
        CHECK(gate(req_json("manage_timer", "{\"action\":\"stop\"}"), default_allow, nullptr, &out) == 0);
        CHECK(out.get("__alertKind") && out.get("__alertKind")->as_str() == "timer");
    }

    // LED opt-in explicit policy and validation.
    {
        const json::Value led_allow = make_allow({"set_led_ring", "set_led_screen", "show_screen_banner"});
        CHECK(gate(req_json("set_led_ring", "{\"mode\":\"spectrum\",\"brightness\":120}"), led_allow) == 0);
        CHECK(gate(req_json("set_led_ring", "{\"brightness\":300}"), led_allow) == 403);
        CHECK(gate(req_json("set_led_screen", "{\"text\":\"hi\",\"scroll_speed\":50}"), led_allow) == 0);
        CHECK(gate(req_json("show_screen_banner", "{\"text\":\"Привет\",\"duration_ms\":2000}"), led_allow) == 0);
        CHECK(gate(req_json("show_screen_banner", "{\"text\":\"\"}"), led_allow) == 403);
        CHECK(gate(req_json("show_screen_banner", "{\"text\":\"x\",\"duration_ms\":50}"), led_allow) == 403);
    }

    // Nesting-safe SessionToolCallScope restores previous flag.
    CHECK(!openstation::tool_scope_detail::in_session_tool_call);
    {
        SessionToolCallScope outer;
        CHECK(openstation::tool_scope_detail::in_session_tool_call);
        {
            SessionToolCallScope inner;
            CHECK(openstation::tool_scope_detail::in_session_tool_call);
        }
        CHECK(openstation::tool_scope_detail::in_session_tool_call); // inner must NOT clear outer
    }
    CHECK(!openstation::tool_scope_detail::in_session_tool_call);

    // Runner: nesting-safe scope active on worker thread + unwrapped domain error JSON with HTTP 200.
    {
        ExternalToolRunner runner(
            [](const std::string&, const json::Value&, const std::atomic<bool>*) {
                json::Value r = json::Value::make_obj();
                r["ok"] = json::Value::make_bool(false);
                r["error"] = json::Value::make_str("domain_error");
                r["inToolScope"] = json::Value::make_bool(openstation::tool_scope_detail::in_session_tool_call);
                return r;
            },
            []() { return false; });
        auto out = runner.call("set_volume", json::Value::make_obj());
        CHECK(out.status == 200);
        CHECK(out.body.get("error") && out.body.get("error")->as_str() == "domain_error");
        CHECK(out.body.get("inToolScope") && out.body.get("inToolScope")->as_bool() == true);
        runner.shutdown();
    }

    // Runner: single-flight busy -> 503 without queue.
    {
        std::atomic<bool> started{false};
        std::atomic<bool> release{false};
        ExternalToolRunner runner(
            [&](const std::string&, const json::Value&, const std::atomic<bool>*) {
                started.store(true);
                while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
                json::Value r = json::Value::make_obj();
                r["ok"] = json::Value::make_bool(true);
                return r;
            },
            []() { return false; }, 2000);
        std::thread t1([&]() { auto r = runner.call("set_volume", json::Value::make_obj()); CHECK(r.status == 200); });
        while (!started.load()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        auto t0 = std::chrono::steady_clock::now();
        auto busy = runner.call("set_volume", json::Value::make_obj());
        CHECK(busy.status == 503);
        CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() < 200);
        release.store(true);
        t1.join();
        runner.shutdown();
    }

    // Runner: 5 s-configured deadline (test 120 ms) returns 504, retains slot until worker exits, then recovers.
    {
        std::atomic<bool> slow_mode{true};
        ExternalToolRunner runner(
            [&](const std::string&, const json::Value&, const std::atomic<bool>* abort) {
                json::Value r = json::Value::make_obj();
                if (slow_mode.load()) {
                    // Uncooperative worker that ignores cancellation for ~400 ms.
                    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
                    while (std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    r["ok"] = json::Value::make_bool(false);
                    r["late"] = json::Value::make_bool(true);
                    return r;
                }
                CHECK(abort != nullptr);
                r["ok"] = json::Value::make_bool(true);
                return r;
            },
            []() { return false; }, 120);
        auto t0 = std::chrono::steady_clock::now();
        auto to = runner.call("set_volume", json::Value::make_obj());
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(to.status == 504);
        CHECK(elapsed >= 100 && elapsed < 350);
        // Worker still running -> next call rejected 503 (slot retained until worker exits).
        auto busy = runner.call("set_volume", json::Value::make_obj());
        CHECK(busy.status == 503);
        std::this_thread::sleep_for(std::chrono::milliseconds(380)); // let worker finish and exit
        slow_mode.store(false);
        auto ok = runner.call("set_volume", json::Value::make_obj());
        CHECK(ok.status == 200);
        CHECK(ok.body.get("ok") && ok.body.get("ok")->as_bool() == true);
        runner.shutdown();
    }

    // Runner: assistant priority — reject while session active, and cancel active work on session start.
    {
        std::atomic<bool> session_active{false};
        std::atomic<bool> saw_cancel{false};
        std::atomic<bool> exec_called{false};
        ExternalToolRunner runner(
            [&](const std::string&, const json::Value&, const std::atomic<bool>* abort) {
                exec_called.store(true);
                const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
                while (std::chrono::steady_clock::now() < end) {
                    if (abort && abort->load()) {
                        saw_cancel.store(true);
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                json::Value r = json::Value::make_obj();
                return r;
            },
            [&]() { return session_active.load(); }, 3000);

        session_active.store(true);
        auto rejected = runner.call("set_volume", json::Value::make_obj());
        CHECK(rejected.status == 503 && !exec_called.load());

        session_active.store(false);
        auto t0 = std::chrono::steady_clock::now();
        std::thread t1([&]() {
            auto r = runner.call("set_volume", json::Value::make_obj());
            CHECK(r.status == 503);
        });
        while (!exec_called.load()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        session_active.store(true); // simulate session start
        t1.join();
        // Caller returns promptly without joining worker on the session/caller path; worker
        // observes its cancellation flag on its next bounded poll tick.
        const auto sc_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
        while (!saw_cancel.load() && std::chrono::steady_clock::now() < sc_end)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(saw_cancel.load()); // worker observed cancellation flag without session waiting
        CHECK(elapsed < 800);
        runner.shutdown();
    }

    // Runner: shutdown cancels and joins an active worker cleanly.
    {
        std::atomic<bool> started{false};
        std::atomic<bool> cancel_seen{false};
        auto runner = std::make_unique<ExternalToolRunner>(
            [&](const std::string&, const json::Value&, const std::atomic<bool>* abort) {
                started.store(true);
                while (abort && !abort->load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
                cancel_seen.store(true);
                return json::Value::make_obj();
            },
            []() { return false; }, 10000);
        std::thread t1([&]() { runner->call("set_volume", json::Value::make_obj()); });
        while (!started.load()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        runner->shutdown();
        t1.join();
        CHECK(cancel_seen.load());
    }

    if (g_failures) {
        std::fprintf(stderr, "external_tools_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("external_tools_test: OK\n");
    return 0;
}
