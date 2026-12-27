#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cctype>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "assistant/status_cue_assets.hpp"
#include "utils/json_min.hpp"

namespace openstation {

// Incremental OpenAI Chat Completions SSE parser. Assembles indexed tool_calls into the
// non-streaming message shape expected by AssistantManager's existing tool loop.
class SseChatAssembler {
public:
    static constexpr size_t kMaxRawBytes = 4u * 1024u * 1024u;

    bool feed(const char* data, size_t n) {
        if (!data || n == 0) return true;
        if (raw_.size() + n > kMaxRawBytes) return false;
        raw_.append(data, n);
        line_buf_.append(data, n);
        size_t pos = 0;
        while (true) {
            const auto nl = line_buf_.find('\n', pos);
            if (nl == std::string::npos) break;
            std::string line = line_buf_.substr(pos, nl - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            handle_line(line);
            pos = nl + 1;
        }
        if (pos > 0) line_buf_.erase(0, pos);
        if (line_buf_.size() > (1u << 20)) return false; // bounded single SSE line
        return true;
    }

    void finish() {
        if (!line_buf_.empty()) {
            std::string line = line_buf_;
            line_buf_.clear();
            if (!line.empty() && line.back() == '\r') line.pop_back();
            handle_line(line);
        }
        flush_event();
    }

    bool saw_sse() const { return saw_data_; }
    bool done() const { return done_; }
    bool meaningful() const { return meaningful_; }
    const std::string* speech_text() const {
        return tool_map_.empty() && finish_reason_ != "tool_calls" ? &content_ : nullptr;
    }
    const std::string& raw() const { return raw_; }

    json::Value to_chat_response() const {
        using json::Value;
        Value msg = Value::make_obj();
        msg["role"] = Value::make_str("assistant");
        msg["content"] = Value::make_str(content_);
        if (!tool_map_.empty()) {
            Value tcs = Value::make_arr();
            int ordinal = 0;
            for (const auto& kv : tool_map_) {
                const auto& a = kv.second;
                if (a.name.empty() && a.args.empty() && a.id.empty()) continue;
                Value fn = Value::make_obj();
                fn["name"] = Value::make_str(a.name);
                fn["arguments"] = Value::make_str(a.args.empty() ? "{}" : a.args);
                Value tc = Value::make_obj();
                tc["id"] = Value::make_str(a.id.empty() ? ("call_" + std::to_string(ordinal)) : a.id);
                tc["type"] = Value::make_str("function");
                tc["function"] = std::move(fn);
                tcs.push(std::move(tc));
                ++ordinal;
            }
            if (!tcs.arr_val.empty()) msg["tool_calls"] = std::move(tcs);
        }
        Value choice = Value::make_obj();
        choice["index"] = Value::make_int(0);
        choice["finish_reason"] = Value::make_str(!finish_reason_.empty() ? finish_reason_
            : (msg.get("tool_calls") ? "tool_calls" : "stop"));
        choice["message"] = std::move(msg);
        Value choices = Value::make_arr();
        choices.push(std::move(choice));
        Value out = Value::make_obj();
        out["choices"] = std::move(choices);
        return out;
    }

    // True when a non-stream Chat Completions message carries meaningful first output.
    static bool message_meaningful(const json::Value& msg) {
        const auto nonblank = [](const json::Value* v) {
            if (!v || !v->is_str()) return false;
            for (unsigned char c : v->as_str()) if (std::isspace(c) == 0) return true;
            return false;
        };
        if (nonblank(msg.get("content"))) return true;
        if (nonblank(msg.get("reasoning")) || nonblank(msg.get("reasoning_content"))) return true;
        const auto* tcs = msg.get("tool_calls");
        return tcs && tcs->is_arr() && !tcs->arr_val.empty();
    }

private:
    struct ToolAcc { std::string id, name, args; };
    std::string raw_, line_buf_, data_buf_, content_, reasoning_, finish_reason_;
    std::map<int, ToolAcc> tool_map_;
    bool saw_data_ = false;
    bool done_ = false;
    bool meaningful_ = false;

    static std::string trim_copy(const std::string& s) {
        size_t b = 0, e = s.size();
        while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
        while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
        return s.substr(b, e - b);
    }

    void handle_line(const std::string& line) {
        if (line.empty()) { flush_event(); return; }
        if (line[0] == ':') return; // SSE keepalive comment
        if (line.rfind("data:", 0) == 0) {
            std::string s = line.substr(5);
            if (!s.empty() && s.front() == ' ') s.erase(0, 1);
            if (!data_buf_.empty()) data_buf_ += '\n';
            data_buf_ += s;
        }
    }

    void flush_event() {
        if (data_buf_.empty()) return;
        const std::string payload = trim_copy(data_buf_);
        data_buf_.clear();
        if (payload.empty()) return; // ignore empty keepalive data frames
        if (payload == "[DONE]") { saw_data_ = true; done_ = true; return; }
        json::Value ev;
        if (!json::Parser::parse(payload, ev) || !ev.is_obj()) return;
        const auto* choices = ev.get("choices");
        if (!choices || !choices->is_arr() || choices->arr_val.empty()) return; // usage/keepalive frame
        saw_data_ = true;
        const auto& ch = choices->arr_val.front();
        if (!ch.is_obj()) return;
        if (const auto* fr = ch.get("finish_reason"); fr && fr->is_str() && !fr->as_str().empty())
            finish_reason_ = fr->as_str();
        const auto* delta = ch.get("delta");
        if (!delta || !delta->is_obj()) return;

        if (const auto* c = delta->get("content"); c && c->is_str() && !c->as_str().empty()) {
            content_ += c->as_str();
            if (!trim_copy(c->as_str()).empty()) meaningful_ = true;
        }
        for (const char* rk : {"reasoning", "reasoning_content"}) {
            if (const auto* r = delta->get(rk); r && r->is_str() && !r->as_str().empty()) {
                reasoning_ += r->as_str();
                if (!trim_copy(r->as_str()).empty()) meaningful_ = true;
            }
        }
        if (const auto* tcs = delta->get("tool_calls"); tcs && tcs->is_arr()) {
            for (const auto& tc : tcs->arr_val) {
                if (!tc.is_obj()) continue;
                int idx = tc.get("index") ? tc.get("index")->as_int(0) : 0;
                if (idx < 0 || idx > 63) continue;
                auto& acc = tool_map_[idx];
                if (const auto* id = tc.get("id"); id && id->is_str()) acc.id += id->as_str();
                if (const auto* fn = tc.get("function"); fn && fn->is_obj()) {
                    if (const auto* n = fn->get("name"); n && n->is_str()) acc.name += n->as_str();
                    if (const auto* a = fn->get("arguments"); a && a->is_str()) acc.args += a->as_str();
                }
                meaningful_ = true;
            }
        }
    }
};

// Explicit server rejection of streaming (HTTP 400/422 mentioning stream), never tool errors.
inline bool is_unsupported_stream_rejection(int status, const std::string& body) {
    if (status != 400 && status != 422) return false;
    std::string low = body.substr(0, 16384);
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return low.find("stream") != std::string::npos;
}

// Live reply handoff policy: only verified final answers (never blank/error placeholders)
// prime Fish when no SSE deltas were offered, and never more than once per turn (no replay).
struct LiveReplyHandoff {
    bool sse_offered = false;

    static bool interrupted(bool session_abort, bool running, bool mic_muted, bool listening_state) {
        return session_abort || !running || mic_muted || listening_state;
    }

    static bool deliverable_final(const std::string& answer) {
        for (unsigned char c : answer) {
            if (std::isspace(c) == 0) return true;
        }
        return false;
    }

    template <typename OfferFn>
    bool prime_final(const std::string& answer, bool is_interrupted, OfferFn&& offer_fn) {
        if (sse_offered || is_interrupted || !deliverable_final(answer)) return false;
        sse_offered = true; // mark before callback so reentrant/repeated calls never re-prime
        offer_fn(answer);
        return true;
    }
};

class StatusCueScheduler;

// Thread-local context so tool dispatch (including nested/delegated calls on the same
// thread carrying this turn) can report web_search/fetch_url starts. Scope restores prior value.
inline thread_local StatusCueScheduler* t_turn_cue_scheduler = nullptr;

struct TurnCueThreadScope {
    StatusCueScheduler* prev;
    explicit TurnCueThreadScope(StatusCueScheduler* s) : prev(t_turn_cue_scheduler) { t_turn_cue_scheduler = s; }
    ~TurnCueThreadScope() { t_turn_cue_scheduler = prev; }
};

// One turn-scoped cancellable cue scheduler. Plays embedded PCM only (never synthesizes),
// never blocks tool dispatch, and stops its own active cue (never replies) on stop/cancel.
class StatusCueScheduler {
public:
    struct Callbacks {
        std::function<void(const int16_t*, size_t frames, int rate, uint64_t ticket)> play;
        std::function<void()> clear_playback;
        std::function<bool(uint64_t ticket)> is_playing;
        std::function<bool()> is_aborted;
        std::function<int64_t()> now_ms;
    };

    StatusCueScheduler(Callbacks cb, uint64_t ticket_base, bool start_worker = true)
        : cb_(std::move(cb)), base_ticket_(ticket_base) {
        if (start_worker) worker_ = std::thread([this]() { loop(); });
    }

    ~StatusCueScheduler() { cancel(); }

    // Arm thinking once at the first LLM request of the turn (never during STT).
    void arm_thinking() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stopped_ || thread_quit_ || thinking_arm_requested_ || aborted_now()) return;
            thinking_arm_requested_ = true;
            thinking_armed_ = true;
            arm_ms_ = cb_.now_ms ? cb_.now_ms() : 0;
        }
        cv_.notify_all();
    }

    // First meaningful stream delta / plain response content disarms thinking.
    void note_first_token() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            thinking_armed_ = false;
        }
        cv_.notify_all();
    }

    // First web_search/fetch_url dispatch: consume once per turn, suppress thinking,
    // skip if another cue is active, otherwise post searching without waiting for playback.
    void on_search_dispatch() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stopped_ || search_consumed_) return;
            search_consumed_ = true;
            thinking_armed_ = false;
            suppress_thinking_ = true;
            if (aborted_now()) return;
            const bool other_active = (active_ticket_ != 0 && is_ticket_playing(active_ticket_));
            if (!other_active && cb_.play) {
                const uint64_t tkt = base_ticket_ + 2;
                active_ticket_ = tkt;
                cb_.play(cue_assets::kSearchingCuePcm, cue_assets::kSearchingCueCount, cue_assets::kSearchingCueSampleRate, tkt);
            }
        }
        cv_.notify_all();
    }

    static void notify_thread_search() {
        if (t_turn_cue_scheduler) t_turn_cue_scheduler->on_search_dispatch();
    }

    // Deterministic step (called by worker loop and directly by fake-clock tests).
    void tick() {
        std::lock_guard<std::mutex> lk(mu_);
        if (stopped_ || thread_quit_) return;
        if (aborted_now()) {
            stop_locked_unjoined();
            return;
        }
        if (active_ticket_ != 0 && !is_ticket_playing(active_ticket_)) active_ticket_ = 0;
        if (thinking_armed_ && !suppress_thinking_ && !thinking_played_ && active_ticket_ == 0 &&
            (cb_.now_ms ? cb_.now_ms() : 0) - arm_ms_ >= 2000) {
            const uint64_t tkt = base_ticket_ + 1;
            thinking_played_ = true;
            thinking_armed_ = false;
            active_ticket_ = tkt;
            if (cb_.play) cb_.play(cue_assets::kThinkingCuePcm, cue_assets::kThinkingCueCount, cue_assets::kThinkingCueSampleRate, tkt);
        }
    }

    // Reply or capture takes priority: invalidate pending cues, immediately stop active cue
    // (only its own ticket while still playing) and confirm silence before returning.
    void stop_for_reply_or_capture() { cancel(); }
    void cancel() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            thread_quit_ = true;
            stop_locked_unjoined();
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
        confirm_cue_stopped();
    }

private:
    Callbacks cb_;
    uint64_t base_ticket_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::thread worker_;
    bool thread_quit_ = false;
    bool stopped_ = false;
    bool thinking_arm_requested_ = false;
    bool thinking_armed_ = false;
    bool suppress_thinking_ = false;
    bool thinking_played_ = false;
    bool search_consumed_ = false;
    int64_t arm_ms_ = 0;
    uint64_t active_ticket_ = 0;
    uint64_t last_stopped_ticket_ = 0;

    bool aborted_now() const { return cb_.is_aborted && cb_.is_aborted(); }
    bool is_ticket_playing(uint64_t tkt) const { return cb_.is_playing && cb_.is_playing(tkt); }

    // Caller holds mu_. Never calls clear_playback here (avoid lock-order issues).
    void stop_locked_unjoined() {
        stopped_ = true;
        thinking_armed_ = false;
        suppress_thinking_ = true;
        if (active_ticket_ != 0) {
            last_stopped_ticket_ = active_ticket_;
            active_ticket_ = 0;
        }
    }

    // Runs outside mu_ after stop_ latched. Only touches the cue's own ticket while it plays,
    // and never runs a second time (so it cannot clear a subsequent reply).
    void confirm_cue_stopped() {
        const uint64_t tkt = [&]() {
            std::lock_guard<std::mutex> lk(mu_);
            const uint64_t t = last_stopped_ticket_;
            last_stopped_ticket_ = 0;
            return t;
        }();
        if (tkt == 0) return;
        if (!is_ticket_playing(tkt)) return;
        if (cb_.clear_playback) cb_.clear_playback();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
        while (is_ticket_playing(tkt) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    void loop() {
        while (true) {
            {
                std::unique_lock<std::mutex> lk(mu_);
                if (thread_quit_) return;
                int wait_ms = 50;
                if (thinking_armed_ && cb_.now_ms) {
                    const int64_t rem = arm_ms_ + 2000 - cb_.now_ms();
                    if (rem < 50) wait_ms = rem > 0 ? static_cast<int>(rem) : 0;
                }
                cv_.wait_for(lk, std::chrono::milliseconds(wait_ms), [&] { return thread_quit_; });
                if (thread_quit_) return;
            }
            // Also handle abort-driven active cue cleanup from worker side.
            bool need_abort_stop = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (stopped_) continue;
                if (aborted_now()) { stop_locked_unjoined(); need_abort_stop = true; }
            }
            if (need_abort_stop) { confirm_cue_stopped(); return; }
            tick();
        }
    }
};

} // namespace openstation
