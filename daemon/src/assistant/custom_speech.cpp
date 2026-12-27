#include "assistant/custom_speech.hpp"
#include "net/http_client.hpp"
#include "utils/logger.hpp"

#include <chrono>
#include <cstdio>

namespace openstation {
namespace {

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string json_escape(const std::string& s) {
    json::Value v = json::Value::make_str(s);
    return v.dump(-1);
}

} // namespace

bool http_stt_transcribe(const AssistantConfig& cfg, const std::vector<int16_t>& pcm_16k,
                         std::string& text, std::string& err, std::atomic<bool>* abort_req) {
    text.clear();
    speech::HttpBaseUrl u;
    if (!speech::validate_http_base(cfg.stt_url, u, err)) return false;
    if (cfg.stt_api_key.size() && !speech::valid_api_key(cfg.stt_api_key)) {
        err = "invalid stt api key";
        return false;
    }
    const auto wav = speech::make_pcm16_wav(pcm_16k, 16000);
    const auto mp = speech::make_stt_multipart("----openstationStt7f3a9c1e", wav, cfg.stt_model);
    HttpClientRequest req;
    req.method = "POST";
    req.url = u.stt_endpoint();
    req.headers["Content-Type"] = mp.content_type;
    req.headers["Accept"] = "application/json";
    if (!cfg.stt_api_key.empty()) req.headers["Authorization"] = "Bearer " + cfg.stt_api_key;
    req.body = mp.body;
    req.verify_tls = true;
    req.max_redirects = 0;
    req.timeout_ms = 10000;
    req.max_body_bytes = 256 * 1024;
    req.abort_req = abort_req;
    const auto resp = http_perform(req);
    if (resp.status_code != 200 || resp.truncated || (abort_req && abort_req->load())) {
        err = "stt http failed status=" + std::to_string(resp.status_code);
        return false;
    }
    text = speech::extract_stt_text(resp.body, 4096);
    if (text.empty()) {
        err = "stt empty or invalid json";
        return false;
    }
    return true;
}

CustomWsStt::~CustomWsStt() { cancel(); }

bool CustomWsStt::start(const AssistantConfig& cfg, std::string& err,
                        std::function<void(const std::string&)> partial_cb) {
    speech::WsSttUrl u;
    if (!speech::validate_ws_stt_url(cfg.stt_url, u, err)) return false;
    if (!cfg.stt_api_key.empty() && !speech::valid_api_key(cfg.stt_api_key)) {
        err = "invalid stt api key";
        return false;
    }
    on_partial_ = std::move(partial_cb);
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        queue_.clear();
        queued_samples_ = 0;
        input_done_ = false;
        cancel_ = false;
    }
    {
        std::lock_guard<std::mutex> rl(res_mu_);
        partial_.clear();
        finals_.clear();
    }
    overflow_.store(false);
    finished_.store(false);
    worker_ = std::thread([this, u, key = cfg.stt_api_key]() { worker_loop(u, key); });
    return true;
}

void CustomWsStt::push_pcm(const int16_t* samples, size_t count) {
    if (!samples || count == 0 || overflow_.load()) return;
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        if (input_done_ || cancel_) return;
        constexpr size_t kMaxQueuedSamples = 16000 * 16; // bounded utterance (<=16 s of unsent PCM)
        if (queued_samples_ + count > kMaxQueuedSamples) {
            overflow_.store(true);
            cancel_ = true;
            q_cv_.notify_all();
            ws_.request_abort();
            return;
        }
        queue_.emplace_back(samples, samples + count);
        queued_samples_ += count;
    }
    q_cv_.notify_one();
}

void CustomWsStt::cancel() {
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        cancel_ = true;
        input_done_ = true;
    }
    ws_.request_abort();
    q_cv_.notify_all();
    if (worker_.joinable() && std::this_thread::get_id() != worker_.get_id()) worker_.join();
}

std::string CustomWsStt::finish_and_take_final(std::atomic<bool>* abort_flag) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        input_done_ = true;
    }
    q_cv_.notify_all();
    {
        std::unique_lock<std::mutex> lk(q_mu_);
        q_cv_.wait_until(lk, deadline, [&] { return finished_.load(); });
    }
    if (!finished_.load() || (abort_flag && abort_flag->load())) ws_.request_abort();
    if (worker_.joinable()) worker_.join();
    std::lock_guard<std::mutex> rl(res_mu_);
    if (overflow_.load()) return {};
    return speech::deepgram_final_transcript(finals_, ""); // accumulated final segments only
}

void CustomWsStt::worker_loop(speech::WsSttUrl u, std::string key) {
    struct FinishGuard {
        CustomWsStt* self;
        TlsWsClient* client;
        ~FinishGuard() {
            client->request_abort();
            client->close();
            self->finished_.store(true);
        }
    } guard{this, &ws_};

    std::vector<std::pair<std::string, std::string>> headers;
    if (!key.empty()) headers.push_back({"Authorization", "Token " + key});
    std::string cerr;
    // Connect timeout <=3 s (bounded); tls_pem empty uses bundled system roots with verified TLS.
    if (!ws_.connect(u.host, u.port, u.path_query, "", cerr, 3000, "", false, headers, nullptr, false, u.tls)) {
        LOGW("CustomSpeech", "WS STT connect failed (%s)", cerr.empty() ? "connect" : "upgrade/handshake");
        return;
    }
    if (u.host.empty()) return;

    bool finalize_sent = false;
    int64_t finish_start_ms = 0;
    while (true) {
        bool is_cancel = false;
        std::vector<int16_t> batch;
        {
            std::unique_lock<std::mutex> lk(q_mu_);
            q_cv_.wait_for(lk, std::chrono::milliseconds(5), [&] {
                return cancel_ || overflow_.load() || !queue_.empty() || input_done_;
            });
            is_cancel = cancel_ || overflow_.load();
            if (!queue_.empty()) {
                batch = std::move(queue_.front());
                queue_.pop_front();
                queued_samples_ -= batch.size();
            }
        }
        if (is_cancel) break;
        if (!batch.empty()) {
            if (!ws_.send_binary(reinterpret_cast<const uint8_t*>(batch.data()), batch.size() * sizeof(int16_t))) break;
        }
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            if (queue_.empty() && input_done_ && !finalize_sent) {
                // Flush the tail on local VAD/PTT end, then gracefully close the Deepgram stream.
                ws_.send_text("{\"type\":\"Finalize\"}");
                ws_.send_text("{\"type\":\"CloseStream\"}");
                finalize_sent = true;
                finish_start_ms = now_ms();
            }
        }
        WsFrame f;
        std::string rerr;
        const WsRecvStatus st = ws_.recv_frame(f, 25, rerr);
        if (st == WsRecvStatus::Frame && f.opcode == 0x01) {
            std::string partial_now;
            bool has_partial = false;
            {
                std::lock_guard<std::mutex> rl(res_mu_);
                const auto before = partial_;
                speech::apply_deepgram_message(f.payload, partial_, finals_);
                if (partial_ != before) { partial_now = partial_; has_partial = true; }
            }
            if (has_partial && on_partial_) on_partial_(partial_now); // replaceable partial display only
        }
        if (st == WsRecvStatus::Closed) break; // clean peer close after finalization
        if (st == WsRecvStatus::Error) break;  // transport/protocol error
        if (finalize_sent && now_ms() - finish_start_ms >= 1800) break; // <=2 s final wait budget
    }
}

bool stream_tts_pcm(const AssistantConfig& cfg, const std::string& segment,
                    std::atomic<bool>* abort_req,
                    const std::function<bool(const std::vector<int16_t>&, bool)>& on_pcm,
                    std::string& err, int timeout_ms) {
    speech::HttpBaseUrl u;
    if (!speech::validate_http_base(cfg.tts_url, u, err)) return false;
    if (!cfg.tts_api_key.empty() && !speech::valid_api_key(cfg.tts_api_key)) {
        err = "invalid tts api key";
        return false;
    }
    // Official Fish SDK sends MessagePack + Accept: */* (JSON stream stalled mid-body on real Fish endpoints).
    // ElevenLabs uses JSON + xi-api-key + /text-to-speech/{voice_id}/stream?output_format=pcm_24000.
    const std::string el_ep = u.elevenlabs_tts ? u.elevenlabs_tts_endpoint(cfg.tts_voice) : std::string();
    if (u.elevenlabs_tts && el_ep.empty()) {
        err = "tts elevenlabs: укажите voice_id голоса в поле Голос (ttsVoice)";
        return false;
    }
    std::string body_bytes;
    if (u.fish_tts) body_bytes = speech::pack_fish_tts_msgpack(segment, cfg.tts_voice, 24000);
    else if (u.elevenlabs_tts) body_bytes = speech::make_elevenlabs_tts_body(segment, cfg.tts_model).dump(-1);
    else body_bytes = speech::make_tts_request_body(segment, cfg.tts_model, cfg.tts_voice, false, 24000).dump(-1);

    HttpClientRequest req;
    req.method = "POST";
    req.url = u.elevenlabs_tts ? el_ep : u.tts_endpoint();
    req.headers["Content-Type"] = u.fish_tts ? "application/msgpack" : "application/json";
    req.headers["Accept"] = (u.fish_tts || u.elevenlabs_tts) ? "*/*" : "audio/pcm";
    if (u.fish_tts && !cfg.tts_model.empty()) req.headers["model"] = cfg.tts_model;
    if (!cfg.tts_api_key.empty()) {
        if (u.elevenlabs_tts) req.headers["xi-api-key"] = cfg.tts_api_key;
        else req.headers["Authorization"] = "Bearer " + cfg.tts_api_key;
    }
    req.body = std::move(body_bytes);
    req.verify_tls = true;
    req.max_redirects = 0;
    req.timeout_ms = timeout_ms;  // total segment cap (session abort still cancels immediately)
    req.idle_timeout_ms = u.fish_tts ? speech::kFishTtsIdleTimeoutMs : speech::kTtsIdleTimeoutMs;
    req.stream_chunked = true;
    req.max_body_bytes = 8 * 1024 * 1024;

    std::vector<int16_t> stashed, tail;
    bool have_stashed = false;
    tail.reserve(4800);
    bool has_tail = false;
    uint8_t tail_byte = 0;
    size_t total_samples = 0;
    size_t total_bytes = 0;
    bool aborted_sink = false;

    req.abort_req = abort_req;
    req.on_headers = [](const HttpClientResponse& r) {
        std::string ct, ce;
        for (const auto& kv : r.headers) {
            std::string k = kv.first;
            for (char& c : k) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (k == "content-type") ct = kv.second;
            if (k == "content-encoding") ce = kv.second;
        }
        return speech::tts_pcm_headers_ok(r.status_code, ct, ce);
    };
    req.on_body_chunk = [&](const char* data, size_t len) -> bool {
        if (abort_req && abort_req->load()) { aborted_sink = true; return false; }
        total_bytes += len;
        const auto* b = reinterpret_cast<const uint8_t*>(data);
        for (size_t i = 0; i < len; ++i) {
            if (has_tail) {
                const uint16_t u16 = static_cast<uint16_t>(tail_byte | (static_cast<uint16_t>(b[i]) << 8));
                tail.push_back(static_cast<int16_t>(u16));
                has_tail = false;
                ++total_samples;
            } else {
                tail_byte = b[i];
                has_tail = true;
            }
            if (tail.size() >= 4800) {
                std::vector<int16_t> blk(tail.begin(), tail.begin() + 4800);
                tail.erase(tail.begin(), tail.begin() + 4800);
                if (have_stashed && !on_pcm(stashed, false)) { aborted_sink = true; return false; }
                stashed = std::move(blk);
                have_stashed = true;
            }
        }
        return true;
    };

    const auto resp = http_perform(req);
    if (aborted_sink || (abort_req && abort_req->load())) { err = "tts aborted"; return false; }
    if (resp.headers_rejected) {
        err = "tts response headers rejected status=" + std::to_string(resp.status_code);
        return false;
    }
    if (resp.status_code != 200 || !resp.ok || resp.truncated || has_tail || total_samples == 0) {
        err = "tts invalid or truncated pcm: http=" + std::to_string(resp.status_code) +
              " ok=" + (resp.ok ? "1" : "0") + " trunc=" + (resp.truncated ? "1" : "0") +
              " samples=" + std::to_string(total_samples) + " odd=" + (has_tail ? "1" : "0") +
              " bytes=" + std::to_string(total_bytes) +
              (resp.error.empty() ? "" : (" (" + resp.error + ")"));
        return false;
    }
    std::vector<int16_t> final_blk = std::move(stashed);
    final_blk.insert(final_blk.end(), tail.begin(), tail.end());
    if (final_blk.empty() || !on_pcm(final_blk, true)) { err = "tts playback enqueue failed"; return false; }
    return true;
}

} // namespace openstation
