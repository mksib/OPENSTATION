#pragma once

// Safe external tool policy and owned single-flight runner for POST /api/tools/call.
// Pure policy helpers are inline and link-free so config.cpp and unit tests can use
// them without pulling in main.cpp.

#include "assistant/tool_call_scope.hpp"
#include "utils/json_min.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace openstation {

inline constexpr size_t kExternalToolMaxBodyBytes = 16 * 1024;
inline constexpr int kExternalToolDefaultTimeoutMs = 5000;

inline const std::set<std::string>& external_tool_universe() {
    static const std::set<std::string> kNames = {
        "set_volume", "get_device_status", "set_eq_preset", "music_control", "manage_timer",
        "set_led_ring", "set_led_screen", "show_screen_banner",
    };
    return kNames;
}

inline std::vector<std::string> default_http_tool_allowlist() {
    return {"set_volume", "get_device_status", "set_eq_preset", "music_control", "manage_timer"};
}

inline bool is_valid_http_tool_allowlist_vec(const std::vector<std::string>& names) {
    const auto& universe = external_tool_universe();
    for (const auto& n : names) {
        if (universe.find(n) == universe.end()) return false;
    }
    return true;
}

inline bool is_valid_http_tool_allowlist_json(const json::Value& v) {
    if (!v.is_arr()) return false;
    for (const auto& el : v.arr_val) {
        if (!el.is_str() || external_tool_universe().find(el.as_str()) == external_tool_universe().end())
            return false;
    }
    return true;
}

// Returns false (caller rejects with HTTP 400) for invalid patch updates. Only the
// eight built-in names are permitted; LED/banner tools only appear if explicitly listed.
// Omitted key is untouched. Invalid stored JSON fails closed to an empty list (disabled).
inline bool validate_http_tools_patch(const json::Value& ast_patch, std::string& err) {
    if (!ast_patch.is_obj()) return true;
    const auto* h = ast_patch.get("httpToolAllowlist");
    if (!h) return true;
    if (!is_valid_http_tool_allowlist_json(*h)) {
        err = "httpToolAllowlist must be an array containing only allowed built-in tool names";
        return false;
    }
    return true;
}

namespace ext_tools_detail {

inline bool is_integer_in(const json::Value* v, int lo, int hi) {
    if (!v || !v->is_num()) return false;
    const double d = v->as_double(-1e30);
    return d >= static_cast<double>(lo) && d <= static_cast<double>(hi) && std::trunc(d) == d;
}

inline bool is_text(const json::Value* v, size_t max_len, bool allow_empty = true) {
    if (!v || !v->is_str()) return false;
    const std::string& s = v->as_str();
    if (s.size() > max_len) return false;
    if (!allow_empty && s.empty()) return false;
    for (unsigned char c : s) {
        if (c == 0 || (c < 0x20 && c != ' ' && c != '\n')) return false;
    }
    return true;
}

inline bool valid_hhmm(const std::string& s) {
    if (s.size() != 4 && s.size() != 5) return false;
    const size_t colon = s.size() == 5 ? 2 : 1;
    if (s[colon] != ':') return false;
    for (size_t i = 0; i < s.size(); ++i) {
        if (i == colon) continue;
        if (s[i] < '0' || s[i] > '9') return false;
    }
    int hh = 0, mm = 0;
    if (std::sscanf(s.c_str(), "%d:%d", &hh, &mm) != 2) return false;
    return hh >= 0 && hh <= 23 && mm >= 0 && mm <= 59;
}

inline bool valid_bands_csv(const std::string& s) {
    if (s.empty() || s.size() > 100) return false;
    size_t pos = 0;
    int count = 0;
    while (pos < s.size()) {
        size_t comma = s.find(',', pos);
        std::string tok = (comma == std::string::npos) ? s.substr(pos) : s.substr(pos, comma - pos);
        // Trim spaces around token; reject empty or non-numeric tokens.
        size_t a = tok.find_first_not_of(" \t");
        size_t b = tok.find_last_not_of(" \t");
        if (a == std::string::npos) return false;
        tok = tok.substr(a, b - a + 1);
        char* endp = nullptr;
        double val = std::strtod(tok.c_str(), &endp);
        if (endp != tok.c_str() + tok.size() || !std::isfinite(val) || val < -12.0 || val > 12.0)
            return false;
        if (++count > 10) return false;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return count >= 1 && count <= 10;
}

inline bool valid_volume_args(const json::Value& a) {
    for (const auto& kv : a.obj_val) {
        if (kv.first != "percent" && kv.first != "direction" &&
            kv.first != "steps" && kv.first != "target") return false;
    }
    const auto* pct = a.get("percent");
    const auto* dir = a.get("direction");
    const auto* steps = a.get("steps");
    const auto* target = a.get("target");
    if ((pct && dir) || target && !target->is_str()) return false;
    const std::string stage = target ? target->as_str() : "all";
    if (target && stage != "all" && stage != "woofer" && stage != "tweeters" && stage != "headphones")
        return false;
    if (pct) {
        return is_integer_in(pct, 0, 100) && !steps;
    }
    if (!dir || !dir->is_str() || stage != "all") return false;
    const std::string d = dir->as_str();
    if (d == "mute") return !steps;
    if (d != "up" && d != "down") return false;
    return !steps || is_integer_in(steps, 1, 10);
}

inline bool valid_music_args(const json::Value& a) {
    const auto* act_v = a.get("action");
    if (!act_v || !act_v->is_str()) return false;
    const std::string act = act_v->as_str();
    static const std::set<std::string> kTransport = {
        "play", "pause", "play_pause", "toggle", "stop", "next", "prev", "previous",
        "fast_forward", "rewind",
    };
    if (act != "seek" && kTransport.find(act) == kTransport.end()) return false;
    for (const auto& kv : a.obj_val) {
        if (kv.first == "action") continue;
        if (act != "seek") return false; // transport: only action (plus ignored flags already stripped)
        if (kv.first != "seconds" && kv.first != "position_sec" && kv.first != "mode") return false;
    }
    if (act != "seek") return true;
    // Match music::normalize_voice_seek constraints without mutating input.
    const auto* pos = a.get("position_sec");
    const auto* sec = a.get("seconds");
    const auto* mode = a.get("mode");
    if ((pos != nullptr) == (sec != nullptr)) return false;
    if (mode && (!mode->is_str() || (mode->as_str() != "absolute" && mode->as_str() != "relative"))) return false;
    if (pos && mode && mode->as_str() == "relative") return false;
    const bool absolute = pos || (mode && mode->as_str() == "absolute");
    const double n = (pos ? pos : sec)->as_double(NAN);
    if (!std::isfinite(n) || n != std::trunc(n)) return false;
    if (absolute) return n >= 0.0 && (pos ? pos : sec)->as_i64() <= INT64_MAX / 1000;
    return n != 0.0 && n >= -600.0 && n <= 600.0;
}

inline bool valid_timer_args(const json::Value& raw, json::Value& out) {
    std::string act = "list";
    if (const auto* a = raw.get("action")) {
        if (!a->is_str()) return false;
        act = a->as_str();
    }
    if (act != "set" && act != "list" && act != "cancel" && act != "stop") return false;
    for (const auto& kv : raw.obj_val) {
        if (kv.first == "action") continue;
        if (act == "list") return false;
        if (act == "set") {
            if (kv.first != "seconds" && kv.first != "minutes" && kv.first != "at_time" &&
                kv.first != "label" && kv.first != "mode") return false; // no plugin_action, no special modes
        } else { // cancel / stop: timer target only; __alertKind already forbidden below
            if (kv.first != "target") return false;
        }
    }
    if (act == "set") {
        if (const auto* m = raw.get("mode"); m && (!m->is_str() || m->as_str() != "alert")) return false;
        if (const auto* l = raw.get("label"); l && !is_text(l, 120, true)) return false;
        bool any_time = false;
        if (const auto* s = raw.get("seconds")) {
            if (!is_integer_in(s, 1, 86400)) return false;
            any_time = true;
        }
        if (const auto* m = raw.get("minutes")) {
            if (!is_integer_in(m, 1, 1440)) return false;
            any_time = true;
        }
        if (const auto* t = raw.get("at_time")) {
            if (!t->is_str() || !valid_hhmm(t->as_str())) return false;
            any_time = true;
        }
        if (!any_time) return false;
        // Force ordinary alert timer: label words cannot select sleep/stop modes.
        out["mode"] = json::Value::make_str("alert");
        return true;
    }
    if (const auto* t = raw.get("target"); t && !is_text(t, 120, true)) return false;
    if (act == "cancel" || act == "stop") {
        // Timer-only target: with __alertKind="timer", execute_tool_fn cancels/stops
        // only timers and never touches alarms. Internal callers override args anyway.
        out["__alertKind"] = json::Value::make_str("timer");
    }
    return true;
}

} // namespace ext_tools_detail

// Validates allowlisted tool arguments against strict allowed fields/types/ranges.
// Assistant-control flags (stopSession/silent/assistantControl) are ignored (stripped).
// Internal fields (leading "__"), URLs, service/plugin routing and unknown keys are 403.
inline bool validate_external_tool_args(const std::string& name, const json::Value& raw_args,
                                        json::Value& out_args, std::string& err) {
    err.clear();
    if (!raw_args.is_obj()) {
        err = "arguments must be an object";
        return false;
    }
    json::Value clean = json::Value::make_obj();
    for (const auto& kv : raw_args.obj_val) {
        if (kv.first == "stopSession" || kv.first == "silent" || kv.first == "assistantControl") continue;
        if (kv.first.size() >= 2 && kv.first[0] == '_' && kv.first[1] == '_') {
            err = "internal fields are forbidden";
            return false;
        }
        clean[kv.first] = kv.second;
    }

    using namespace ext_tools_detail;
    bool ok = false;
    if (name == "set_volume") {
        ok = valid_volume_args(clean);
    } else if (name == "get_device_status") {
        ok = clean.obj_val.empty();
    } else if (name == "set_eq_preset") {
        for (const auto& kv : clean.obj_val) {
            if (kv.first != "preset" && kv.first != "bands_csv" && kv.first != "band_hz" &&
                kv.first != "gain_db" && kv.first != "bass_boost") {
                err = "unsupported or routing field in set_eq_preset arguments";
                return false;
            }
        }
        static const std::set<std::string> kPresets = {
            "balanced", "flat", "bass_boost", "vocal", "night", "rock", "electronic", "custom",
        };
        if (const auto* p = clean.get("preset")) {
            if (!p->is_str() || kPresets.find(p->as_str()) == kPresets.end()) {
                err = "invalid EQ preset";
                return false;
            }
        }
        if (const auto* b = clean.get("bands_csv")) {
            if (!b->is_str() || !valid_bands_csv(b->as_str())) {
                err = "bands_csv must list 1..10 values in -12..12";
                return false;
            }
        }
        if (const auto* h = clean.get("band_hz")) {
            if (!is_integer_in(h, 20, 20000)) {
                err = "band_hz out of range";
                return false;
            }
        }
        if (const auto* g = clean.get("gain_db")) {
            if (!g->is_num() || !std::isfinite(g->as_double(NAN)) || g->as_double() < -12.0 || g->as_double() > 12.0) {
                err = "gain_db out of range";
                return false;
            }
        }
        if (const auto* bb = clean.get("bass_boost")) {
            if (!is_integer_in(bb, 0, 100)) {
                err = "bass_boost out of range";
                return false;
            }
        }
        ok = clean.get("preset") || clean.get("bands_csv") || clean.get("band_hz") || clean.get("bass_boost");
    } else if (name == "music_control") {
        ok = valid_music_args(clean);
        if (ok) out_args = clean;
    } else if (name == "manage_timer") {
        out_args = clean;
        ok = valid_timer_args(clean, out_args);
    } else if (name == "set_led_ring") {
        static const std::set<std::string> kModes = {
            "off", "solid", "breathe", "spinner", "rainbow", "music", "voice", "spectrum",
        };
        for (const auto& kv : clean.obj_val) {
            if (kv.first != "mode" && kv.first != "color" && kv.first != "secondary_color" &&
                kv.first != "brightness" && kv.first != "auto_brightness" && kv.first != "speed") {
                err = "unsupported set_led_ring argument";
                return false;
            }
        }
        ok = true;
        if (const auto* m = clean.get("mode")) ok = m->is_str() && kModes.count(m->as_str()) > 0;
        if (ok && clean.get("color")) ok = is_text(clean.get("color"), 32, false);
        if (ok && clean.get("secondary_color")) ok = is_text(clean.get("secondary_color"), 32, false);
        if (ok && clean.get("brightness")) ok = is_integer_in(clean.get("brightness"), 0, 255);
        if (ok && clean.get("auto_brightness")) ok = clean.get("auto_brightness")->is_bool();
        if (ok && clean.get("speed")) ok = is_integer_in(clean.get("speed"), 1, 100);
        if (ok) out_args = clean;
    } else if (name == "set_led_screen") {
        static const std::set<std::string> kModes = {
            "off", "clock", "face", "text", "spectrum", "snake",
        };
        for (const auto& kv : clean.obj_val) {
            if (kv.first != "mode" && kv.first != "text" && kv.first != "color" &&
                kv.first != "brightness" && kv.first != "auto_brightness" && kv.first != "scroll_speed") {
                err = "unsupported set_led_screen argument";
                return false;
            }
        }
        ok = true;
        if (const auto* m = clean.get("mode")) ok = m->is_str() && kModes.count(m->as_str()) > 0;
        if (ok && clean.get("text")) ok = is_text(clean.get("text"), 200, true);
        if (ok && clean.get("color")) ok = is_text(clean.get("color"), 32, false);
        if (ok && clean.get("brightness")) ok = is_integer_in(clean.get("brightness"), 0, 100);
        if (ok && clean.get("auto_brightness")) ok = clean.get("auto_brightness")->is_bool();
        if (ok && clean.get("scroll_speed")) ok = is_integer_in(clean.get("scroll_speed"), 1, 100);
        if (ok) out_args = clean;
    } else if (name == "show_screen_banner") {
        for (const auto& kv : clean.obj_val) {
            if (kv.first != "text" && kv.first != "color" && kv.first != "duration_ms") {
                err = "unsupported show_screen_banner argument";
                return false;
            }
        }
        ok = is_text(clean.get("text"), 200, false);
        if (ok && clean.get("color")) ok = is_text(clean.get("color"), 32, false);
        if (ok && clean.get("duration_ms")) ok = is_integer_in(clean.get("duration_ms"), 500, 20000);
        if (ok) out_args = clean;
    }

    if (!ok) {
        if (err.empty()) err = "prohibited or out-of-range arguments for " + name;
        return false;
    }
    if (name != "manage_timer") out_args = clean;
    return true;
}

// Pre-dispatch policy gate. Returns HTTP status on rejection (400/404/403) or 0 when
// validated and ready for dispatch (name_out, args_out populated).
inline int evaluate_external_tool_request(const std::string& body, bool body_from_file,
                                         const json::Value& allowlist,
                                         const std::function<bool(const std::string&)>& is_known_builtin,
                                         const std::function<bool(const std::string&)>& is_plugin_tool,
                                         std::string& name_out, json::Value& args_out,
                                         std::string& err) {
    err.clear();
    name_out.clear();
    args_out = json::Value::make_obj();
    if (body_from_file || body.empty() || body.size() > kExternalToolMaxBodyBytes) {
        err = "body must be JSON up to 16384 bytes";
        return 400;
    }
    json::Value req;
    if (!json::Parser::parse(body, req) || !req.is_obj()) {
        err = "request must be a JSON object";
        return 400;
    }
    const auto* nv = req.get("name");
    const auto* av = req.get("arguments");
    if (!nv || !nv->is_str() || nv->as_str().empty() || nv->as_str().size() > 128 ||
        nv->as_str().find_first_not_of(" \t\r\n") == std::string::npos ||
        !av || !av->is_obj()) {
        err = "name (nonempty string) and arguments (object) are required";
        return 400;
    }
    const std::string name = nv->as_str();

    // Resolve known built-ins and registered plugin names BEFORE policy so unknown
    // is 404 and known-but-forbidden is 403 regardless of current mode/allowlist.
    const bool builtin = is_known_builtin(name);
    const bool plugin = is_plugin_tool(name);
    if (!builtin && !plugin) {
        err = "unknown tool";
        return 404;
    }

    // Invalid stored policy (or any name outside the fixed 8-name universe) fails closed.
    if (!is_valid_http_tool_allowlist_json(allowlist)) {
        err = "httpToolAllowlist policy invalid";
        return 403;
    }
    if (plugin || !builtin) {
        err = "plugin tools are not permitted over external HTTP API";
        return 403;
    }
    bool listed = false;
    for (const auto& el : allowlist.arr_val) {
        if (el.as_str() == name) { listed = true; break; }
    }
    if (!listed) {
        err = "tool not allowed by httpToolAllowlist";
        return 403;
    }

    std::string arg_err;
    if (!validate_external_tool_args(name, *av, args_out, arg_err)) {
        err = arg_err.empty() ? "prohibited arguments" : arg_err;
        return 403;
    }
    name_out = name;
    return 0;
}

struct ExternalToolCallOutcome {
    int status = 503;
    json::Value body;
};

// Owned single-flight external tool runner.
// - One owned std::thread worker at a time; never detached. Worker captures shared_ptr<Job>
//   and a copy of ExecFn, never `this`.
// - Slot is retained after timeout/cancel until the worker actually exits.
// - Never holds slot mutex or job mutex over execute_tool_fn I/O or session_active().
class ExternalToolRunner {
public:
    using ExecFn = std::function<json::Value(const std::string&, const json::Value&, const std::atomic<bool>*)>;

    ExternalToolRunner(ExecFn exec, std::function<bool()> session_active,
                       int timeout_ms = kExternalToolDefaultTimeoutMs)
        : exec_(std::move(exec)), session_active_(std::move(session_active)), timeout_ms_(timeout_ms > 0 ? timeout_ms : 1) {}

    ~ExternalToolRunner() { shutdown(); }

    ExternalToolRunner(const ExternalToolRunner&) = delete;
    ExternalToolRunner& operator=(const ExternalToolRunner&) = delete;

    // Non-blocking signal to abort active external work (safe to call on session start).
    void cancel_active() {
        std::shared_ptr<Job> job;
        {
            std::lock_guard<std::mutex> lk(mu_);
            job = active_job_;
        }
        if (job) {
            job->cancel.store(true, std::memory_order_release);
            job->cv.notify_all();
        }
    }

    ExternalToolCallOutcome call(const std::string& name, const json::Value& args) {
        if (session_active_ && session_active_()) {
            return make_error(503, "assistant session active");
        }

        std::shared_ptr<Job> job;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (closed_) return make_error(503, "tool API shutting down");
            if (worker_.joinable()) {
                if (active_job_ && active_job_->exited.load(std::memory_order_acquire)) {
                    // Worker already exited: join is bounded and does not wait on user I/O.
                    worker_.join();
                    active_job_.reset();
                } else {
                    return make_error(503, "another external tool call is still running");
                }
            }
            job = std::make_shared<Job>();
            active_job_ = job;
            ExecFn exec = exec_;
            try {
                worker_ = std::thread([job, exec, name, args]() {
                    SessionToolCallScope tool_scope; // nesting-safe thread-local scope
                    json::Value result = json::Value::make_obj();
                    if (!job->cancel.load(std::memory_order_acquire)) {
                        // Pass our own cancellation flag as abort_req; check again inside tools.
                        result = exec(name, args, &job->cancel);
                    } else {
                        result["ok"] = json::Value::make_bool(false);
                        result["error"] = json::Value::make_str("cancelled");
                    }
                    {
                        std::lock_guard<std::mutex> jlk(job->mu);
                        job->result = std::move(result);
                        job->done = true;
                    }
                    job->cv.notify_all();
                    job->exited.store(true, std::memory_order_release);
                });
            } catch (...) {
                active_job_.reset();
                return make_error(503, "failed to start tool worker");
            }
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms_);
        while (true) {
            {
                std::unique_lock<std::mutex> jlk(job->mu);
                if (job->done) {
                    ExternalToolCallOutcome out;
                    out.status = 200;
                    out.body = job->result; // unwrapped tool JSON including domain errors
                    return out;
                }
                if (job->cv.wait_until(jlk, std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(25)),
                                       [&]() { return job->done; })) {
                    ExternalToolCallOutcome out;
                    out.status = 200;
                    out.body = job->result;
                    return out;
                }
            }
            // Outside all locks: check assistant priority and shutdown flag.
            if (session_active_ && session_active_()) {
                job->cancel.store(true, std::memory_order_release);
                job->cv.notify_all();
                return make_error(503, "external tool cancelled: assistant session started");
            }
            if (closed_.load(std::memory_order_acquire)) {
                job->cancel.store(true, std::memory_order_release);
                return make_error(503, "tool API shutting down");
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                job->cancel.store(true, std::memory_order_release);
                // Slot (worker_ + active_job_) intentionally retained until worker exits.
                return make_error(504, "external tool call timed out after 5 seconds");
            }
        }
    }

    // Cancel and join before dependencies shut down. Idempotent.
    void shutdown() {
        std::thread t;
        {
            std::lock_guard<std::mutex> lk(mu_);
            closed_.store(true, std::memory_order_release);
            if (active_job_) active_job_->cancel.store(true, std::memory_order_release);
            if (worker_.joinable()) t = std::move(worker_);
        }
        if (t.joinable()) t.join(); // no locks held during join
        {
            std::lock_guard<std::mutex> lk(mu_);
            active_job_.reset();
        }
    }

private:
    struct Job {
        std::atomic<bool> cancel{false};
        std::atomic<bool> exited{false};
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        json::Value result;
    };

    static ExternalToolCallOutcome make_error(int status, const std::string& msg) {
        json::Value e = json::Value::make_obj();
        e["error"] = json::Value::make_str(msg);
        return {status, std::move(e)};
    }

    ExecFn exec_;
    std::function<bool()> session_active_;
    int timeout_ms_;
    std::mutex mu_;
    std::thread worker_;
    std::shared_ptr<Job> active_job_;
    std::atomic<bool> closed_{false};
};

} // namespace openstation
