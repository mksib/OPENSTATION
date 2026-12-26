#include "assistant/session_pair_context.hpp"
#include "assistant/local_commands.hpp"
#include "config.hpp"
#include <assert.h>
#include <iostream>

using namespace openstation;

int main() {
    // Default missing followUpSec = 6; explicit 0, 8 and 30 preserved (0 disables).
    {
        DaemonConfig c;
        assert(c.assistant.follow_up_sec == 6);
        for (int v : {0, 8, 30, 4}) {
            json::Value j;
            const std::string body = "{\"assistant\":{\"followUpSec\":" + std::to_string(v) + "}}";
            assert(json::Parser::parse(body, j));
            c.from_json(j);
            c.sanitize_and_validate();
            assert(c.assistant.follow_up_sec == v);
        }
        DaemonConfig fresh;
        json::Value empty_ast = json::Value::make_obj();
        json::Value root = json::Value::make_obj();
        root["assistant"] = empty_ast;
        fresh.from_json(root);
        assert(fresh.assistant.follow_up_sec == 6);
    }

    // Whole-pair eviction above 16 KiB, no partial pairs, duplicate suppression, no blanks.
    SessionPairList pairs;
    append_completed_pair(pairs, "", "empty user");
    assert(pairs.empty());
    append_completed_pair(pairs, "u1", "a1");
    append_completed_pair(pairs, "u1", "a1"); // exact consecutive duplicate ignored
    assert(pairs.size() == 1);
    const std::string big(9000, 'x');
    append_completed_pair(pairs, big + "_1", "reply1"); // 9006+6 > 16384 total with previous -> evicts oldest
    append_completed_pair(pairs, big + "_2", "reply2"); // pushes over 16 KiB -> evicts previous whole pair
    for (const auto& p : pairs) assert(p.user != big.substr(0, 9000));
    size_t total = 0;
    for (const auto& p : pairs) { assert(!p.user.empty() && !p.assistant.empty()); total += p.user.size() + p.assistant.size(); }
    assert(total <= 16384);
    // Single pair larger than budget cannot fit whole -> evicted completely (never partial).
    SessionPairList huge;
    append_completed_pair(huge, std::string(20000, 'z'), "short");
    assert(huge.empty());

    // make_chat_request inserts prior pairs strictly between system and current user for PC.
    {
        AssistantConfig cfg;
        cfg.routing = "pc";
        cfg.pc_address = "192.168.1.50:1234";
        cfg.pc_model = "test-model";
        SessionPairList hist;
        append_completed_pair(hist, "первый вопрос", "первый ответ");
        append_completed_pair(hist, "второй вопрос", "второй ответ");
        HttpClientRequest req;
        assert(local_voice::make_chat_request(cfg, "текущий вопрос", req, hist));
        json::Value body;
        assert(json::Parser::parse(req.body, body));
        const auto* msgs = body.get("messages");
        assert(msgs && msgs->is_arr() && msgs->arr_val.size() == 6); // 1 system + 2 pairs + current user
        assert(msgs->arr_val[0].get("role")->as_str() == "system");
        assert(msgs->arr_val[1].get("role")->as_str() == "user" && msgs->arr_val[1].get("content")->as_str() == "первый вопрос");
        assert(msgs->arr_val[2].get("role")->as_str() == "assistant" && msgs->arr_val[2].get("content")->as_str() == "первый ответ");
        assert(msgs->arr_val[3].get("role")->as_str() == "user" && msgs->arr_val[3].get("content")->as_str() == "второй вопрос");
        assert(msgs->arr_val[4].get("role")->as_str() == "assistant" && msgs->arr_val[4].get("content")->as_str() == "второй ответ");
        assert(msgs->arr_val[5].get("role")->as_str() == "user" && msgs->arr_val[5].get("content")->as_str() == "текущий вопрос");

        // No prior pairs -> stock 2-message shape unchanged; over-budget list evicted inside make_chat_request.
        HttpClientRequest plain;
        assert(local_voice::make_chat_request(cfg, "один", plain));
        json::Value pb;
        assert(json::Parser::parse(plain.body, pb));
        assert(pb.get("messages")->arr_val.size() == 2);

        SessionPairList over;
        append_completed_pair(over, std::string(12000, 'a'), "b");
        // append_completed_pair enforces budget; also verify chat_body enforcement directly with raw oversized list.
        SessionPairList raw_over;
        raw_over.push_back({std::string(12000, 'a'), "b1"});
        raw_over.push_back({std::string(12000, 'c'), "b2"}); // 24 KB raw input -> oldest whole pair evicted
        HttpClientRequest bounded_req;
        assert(local_voice::make_chat_request(cfg, "текущий", bounded_req, raw_over));
        json::Value bb;
        assert(json::Parser::parse(bounded_req.body, bb));
        const auto* bm = bb.get("messages");
        assert(bm->arr_val.size() == 4); // system + 1 surviving pair + current user
        assert(bm->arr_val[1].get("content")->as_str()[0] == 'c');
    }

    std::cout << "session_pair_context_test OK\n";
    return 0;
}
