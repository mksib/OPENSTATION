#include "assistant/local_commands.hpp"
#include "assistant/pc_endpoint.hpp"
#include "assistant/speech_policy.hpp"
#include "config.hpp"
#include "utils/json_min.hpp"

#include <cassert>
#include <cstdio>
#include <iostream>
#include <string>

using namespace openstation;
using openstation::pc::PcOrigin;
using openstation::pc::parse_pc_origin;
using local_voice::make_chat_request;
using local_voice::valid_pc;

static PcOrigin parse_ok(const std::string& s) {
    PcOrigin o;
    std::string err;
    const bool ok = parse_pc_origin(s, o, err);
    if (!ok) {
        std::cerr << "expected valid PC origin: " << s << " err=" << err << "\n";
        std::abort();
    }
    return o;
}

static void expect_bad(const std::string& s) {
    PcOrigin o;
    std::string err;
    if (parse_pc_origin(s, o, err) || valid_pc(s)) {
        std::cerr << "expected invalid PC origin accepted: " << s << "\n";
        std::abort();
    }
}

int main() {
    // 1. Origin parsing: legacy host:port, explicit http(s), DNS, IPv4, bracketed IPv6, default ports.
    assert(parse_ok("192.168.1.20:1234").chat_url == "http://192.168.1.20:1234/v1/chat/completions");
    assert(parse_ok("host.local:8080/").origin == "http://host.local:8080");
    assert(parse_ok("example.org:80").origin == "http://example.org");
    assert(parse_ok("http://example.org").origin == "http://example.org");
    assert(parse_ok("http://example.org/").origin == "http://example.org");
    assert(parse_ok("https://example.org").origin == "https://example.org");
    assert(parse_ok("https://8.8.8.8:443").origin == "https://8.8.8.8");
    assert(parse_ok("http://8.8.8.8:1234").origin == "http://8.8.8.8:1234");
    assert(parse_ok("http://[::1]:11434/").chat_url == "http://[::1]:11434/v1/chat/completions");
    assert(parse_ok("http://[2001:DB8::1]").origin == "http://[2001:db8::1]");
    assert(parse_ok("https://[::1]").origin == "https://[::1]");

    for (auto bad : {
             "", "pc.local", "http://", "https:///path", "ftp://host:80", "ws://host:80",
             "http://host:0", "host:0", "host:65536", "host:abc", "host:", "host:80:",
             "http://host/path", "http://host/v1/chat/completions", "host:80/v1",
             "http://user:pass@host:80", "http://user@host", "host@80",
             "http://host?x=1", "http://host#frag", "host:80?x=1", "host:80#f",
             "http://::1:8080", "::1:8080", "http://[not-ipv6]:80", "http://999.1.1.1:80",
             "http://bad host:80", " host:80", "host:80 ", "http://host:80\\evil",
             "http://-bad.com:80", "http://bad-.com:80",
         }) {
        expect_bad(bad);
    }

    // 2. make_chat_request URL, no redirects, Bearer pcApiKey only on PC.
    HttpClientRequest req;
    AssistantConfig cfg;
    cfg.routing = "pc";
    cfg.pc_address = "https://llm.lan:8443/";
    cfg.pc_model = "qwen";
    cfg.pc_api_key = "pc-secret-token";
    assert(make_chat_request(cfg, "hi", req));
    assert(req.url == "https://llm.lan:8443/v1/chat/completions");
    assert(req.headers.count("Authorization") && req.headers.at("Authorization") == "Bearer pc-secret-token");
    assert(req.max_redirects == 0);
    assert(req.verify_tls);

    cfg.pc_address = "192.168.1.50:11434";
    cfg.pc_api_key.clear();
    assert(make_chat_request(cfg, "hi", req));
    assert(req.url == "http://192.168.1.50:11434/v1/chat/completions");
    assert(!req.headers.count("Authorization"));

    // Never send pcApiKey to cloud or other providers.
    cfg.routing = "cloud";
    cfg.cloud_provider = "deepseek";
    cfg.cloud_model = "deepseek-chat";
    cfg.cloud_api_key = "cloud-key";
    cfg.pc_api_key = "pc-secret-token";
    assert(make_chat_request(cfg, "hi", req));
    assert(req.headers.count("Authorization") && req.headers.at("Authorization") == "Bearer cloud-key");

    // 3. PC prompt reflects tools toggle.
    cfg.routing = "pc";
    cfg.pc_address = "10.0.0.2:8000";
    cfg.pc_model = "llama";
    cfg.pc_tools_enabled = false;
    auto body_off = local_voice::chat_body(cfg, "привет").dump(-1);
    assert(body_off.find("не имеешь инструментов") != std::string::npos);
    cfg.pc_tools_enabled = true;
    auto body_on = local_voice::chat_body(cfg, "привет").dump(-1);
    assert(body_on.find("не имеешь инструментов") == std::string::npos);
    assert(body_on.find("tools") != std::string::npos);

    // 4. Config secret lifecycle and validation.
    DaemonConfig c;
    assert(!c.assistant.pc_tools_enabled);
    assert(c.assistant.pc_api_key.empty());

    std::string jerr;
    json::Value patch = json::Value::make_obj();
    patch["assistant"] = json::Value::make_obj();
    patch["assistant"]["pcAddress"] = json::Value::make_str("http://pc.lan:8080");
    patch["assistant"]["pcToolsEnabled"] = json::Value::make_bool(true);
    patch["assistant"]["pcApiKey"] = json::Value::make_str("pc_key_1");
    std::string perr;
    assert(openstation::speech::validate_pc_patch(patch.get("assistant"), c.assistant, perr));
    c.from_json(patch);
    assert(c.assistant.pc_tools_enabled);
    assert(c.assistant.pc_api_key == "pc_key_1");
    auto pub = c.to_json().dump(-1);
    assert(pub.find("pc_key_1") == std::string::npos);
    assert(c.to_json()["assistant"]["pcApiKey"].as_str().empty());
    assert(c.to_json()["assistant"]["pcApiKeySet"].as_bool());

    // Omitted or blank key preserves.
    json::Value p2 = json::Value::make_obj();
    p2["assistant"] = json::Value::make_obj();
    p2["assistant"]["pcAddress"] = json::Value::make_str("http://pc.lan:8080/"); // same origin
    c.from_json(p2);
    assert(c.assistant.pc_api_key == "pc_key_1");
    p2["assistant"]["pcApiKey"] = json::Value::make_str("");
    c.from_json(p2);
    assert(c.assistant.pc_api_key == "pc_key_1");

    // Origin change clears key unless replaced.
    json::Value p3 = json::Value::make_obj();
    p3["assistant"] = json::Value::make_obj();
    p3["assistant"]["pcAddress"] = json::Value::make_str("https://other.lan");
    c.from_json(p3);
    assert(c.assistant.pc_api_key.empty());
    assert(!c.to_json()["assistant"]["pcApiKeySet"].as_bool());

    p3["assistant"]["pcApiKey"] = json::Value::make_str("pc_key_2");
    c.from_json(p3);
    assert(c.assistant.pc_api_key == "pc_key_2");

    // Explicit null or pcApiKeyClear clears.
    json::Value p4 = json::Value::make_obj();
    p4["assistant"] = json::Value::make_obj();
    p4["assistant"]["pcApiKey"] = json::Value::make_null();
    c.from_json(p4);
    assert(c.assistant.pc_api_key.empty());

    patch["assistant"]["pcApiKey"] = json::Value::make_str("pc_key_3");
    c.from_json(patch);
    json::Value p5 = json::Value::make_obj();
    p5["assistant"] = json::Value::make_obj();
    p5["assistant"]["pcApiKeyClear"] = json::Value::make_bool(true);
    c.from_json(p5);
    assert(c.assistant.pc_api_key.empty());

    // Validation rejects CRLF/control keys, bad origins, non-bool pcToolsEnabled.
    auto expect_patch_bad = [&](const std::string& field, json::Value val) {
        json::Value p = json::Value::make_obj();
        p[field] = val;
        std::string e;
        if (openstation::speech::validate_pc_patch(&p, c.assistant, e)) {
            std::cerr << "expected invalid pc patch accepted: " << field << "\n";
            std::abort();
        }
    };
    expect_patch_bad("pcApiKey", json::Value::make_str("abc\r\nX-Inject: 1"));
    expect_patch_bad("pcApiKey", json::Value::make_str("bad key"));
    expect_patch_bad("pcApiKey", json::Value::make_int(42));
    expect_patch_bad("pcAddress", json::Value::make_str("http://h:80/v1"));
    expect_patch_bad("pcToolsEnabled", json::Value::make_str("yes"));

    // Private save persists raw pcApiKey; to_json never does.
    std::string tmp = "/tmp/openstation_pc_cfg_test.json";
    std::remove(tmp.c_str());
    patch["assistant"]["pcApiKey"] = json::Value::make_str("persisted_pc_secret");
    c.from_json(patch);
    c.path = tmp;
    assert(c.save());
    DaemonConfig loaded;
    loaded.path = tmp;
    assert(loaded.load());
    assert(loaded.assistant.pc_api_key == "persisted_pc_secret");
    assert(loaded.to_json().dump(-1).find("persisted_pc_secret") == std::string::npos);
    std::remove(tmp.c_str());

    std::cout << "pc_transport_test OK\n";
    return 0;
}
