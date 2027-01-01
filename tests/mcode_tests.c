#if !defined(_WIN32) && !defined(__APPLE__)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#endif

#include "app_config.h"
#include "mcode_agent.h"
#include "mcode_android.h"
#include "mcode_android_grpc.h"
#include "mcode_ios.h"
#include "mcode_cli_updates.h"
#include "mcode_crypto.h"
#include "mcode_editor.h"
#include "mcode_files.h"
#include "mcode_git.h"
#include "mcode_net.h"
#include "mcode_proc.h"
#include "mcode_relay.h"
#include "mcode_remote.h"
#include "mcode_remote_proto.h"
#include "mcode_serve.h"
#include "mcode_store.h"
#include "mcode_ui_internal.h"
#include "platform.h"

#include <math.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <direct.h>
#include <process.h>
#include <sys/stat.h>
#define getpid _getpid
#else
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

static int g_failures = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

#define CHECK_STR(got, want) do { \
    const char *_g = (got); \
    const char *_w = (want); \
    if (!_g || !_w || strcmp(_g, _w) != 0) { \
        fprintf(stderr, "FAIL %s:%d: got '%s', want '%s'\n", \
                __FILE__, __LINE__, _g ? _g : "(null)", _w ? _w : "(null)"); \
        g_failures++; \
    } \
} while (0)

static void make_temp_dir(char *out, size_t cap, const char *tag) {
    static int seq = 0;
    const char *base = getenv("TMPDIR");
#ifdef _WIN32
    if (!base || !base[0]) base = getenv("TEMP");
    if (!base || !base[0]) base = ".";
#else
    if (!base || !base[0]) base = "/tmp";
#endif
    size_t blen = strlen(base);
    while (blen > 1 && (base[blen - 1] == '/' || base[blen - 1] == '\\')) --blen;
    snprintf(out, cap, "%.*s/mcode-test-%s-%d-%d",
             (int)blen, base, tag, (int)getpid(), ++seq);
#ifdef _WIN32
    (void)_mkdir(out);
#else
    (void)mkdir(out, 0755);
#endif
}

static void test_agent_parsers(void) {
    /* 1. Codex rate limits */
    const char *rl_json =
        "{\"rateLimits\":{\"planType\":\"plus\","
        "\"primary\":{\"usedPercent\":42,\"windowDurationMins\":300,\"resetsAt\":1800000000},"
        "\"secondary\":{\"usedPercent\":17,\"windowDurationMins\":10080,\"resetsAt\":1800500000},"
        "\"credits\":{\"hasCredits\":true,\"unlimited\":false,\"balance\":\"12.50\"}}}";
    mcode_provider_quota q;
    memset(&q, 0, sizeof q);
    CHECK(mcode_agent_parse_codex_rate_limits_json(rl_json, strlen(rl_json), &q));
    CHECK(q.available);
    CHECK_STR(q.plan, "plus");
    CHECK(q.primary.available && q.primary.used_percent == 42 && q.primary.window_mins == 300);
    CHECK(q.secondary.available && q.secondary.used_percent == 17);
    CHECK(q.has_credits && !q.unlimited_credits);
    CHECK_STR(q.credits_balance, "12.50");

    /* 2. Codex reset consume outcomes */
    char err[160] = "";
    const char *rc_ok = "{\"result\":{\"outcome\":\"reset\"}}";
    CHECK(mcode_agent_parse_codex_reset_consume_json(rc_ok, strlen(rc_ok), err, sizeof err) ==
          MCODE_RESET_OUTCOME_RESET);
    const char *rc_none = "{\"result\":{\"outcome\":\"noCredit\"}}";
    CHECK(mcode_agent_parse_codex_reset_consume_json(rc_none, strlen(rc_none), err, sizeof err) ==
          MCODE_RESET_OUTCOME_NO_CREDIT);

    /* 3. Claude auth JSON */
    const char *cl_auth = "{\"loggedIn\":true,\"authMethod\":\"claude.ai\",\"subscriptionType\":\"max\"}";
    memset(&q, 0, sizeof q);
    CHECK(mcode_agent_parse_claude_auth_json(cl_auth, strlen(cl_auth), &q));
    CHECK(q.auth_checked && q.logged_in);
    CHECK_STR(q.auth_method, "claude.ai");
    CHECK_STR(q.plan, "max");

    /* 4. Codex models JSON */
    const char *cm_json =
        "{\"models\":[{\"slug\":\"gpt-5-codex\",\"display_name\":\"GPT-5 Codex\","
        "\"visibility\":\"list\",\"context_window\":256000,"
        "\"default_reasoning_level\":\"high\","
        "\"supported_reasoning_levels\":[{\"effort\":\"medium\"},{\"effort\":\"high\"}]}]}";
    mcode_model_option opts[8];
    int n = mcode_agent_parse_codex_models_json(cm_json, strlen(cm_json), opts, 8);
    CHECK(n == 1);
    if (n == 1) {
        CHECK_STR(opts[0].id, "gpt-5-codex");
        CHECK_STR(opts[0].label, "GPT-5 Codex");
        CHECK(opts[0].context_window == 256000);
        CHECK(opts[0].effort_count == 2);
    }

    /* 5. Codex config TOML */
    const char *toml = "model = \"gpt-5-codex\"\nmodel_reasoning_effort = \"xhigh\"\nservice_tier = \"fast\"\n";
    char m_out[64] = "", e_out[32] = "";
    bool fast_out = false;
    mcode_agent_parse_codex_config_toml(toml, m_out, sizeof m_out, e_out, sizeof e_out, &fast_out);
    CHECK_STR(m_out, "gpt-5-codex");
    CHECK_STR(e_out, "xhigh");
    CHECK(fast_out);

    /* 6. Claude settings JSON */
    const char *cs_json = "{\"model\":\"claude-opus-4-6\",\"effortLevel\":\"high\"}";
    m_out[0] = '\0'; e_out[0] = '\0';
    mcode_agent_parse_claude_settings_json(cs_json, strlen(cs_json), m_out, sizeof m_out, e_out, sizeof e_out);
    CHECK_STR(m_out, "claude-opus-4-6");
    CHECK_STR(e_out, "high");

    /* 7. Title & commit message sanitization */
    char title[128] = "";
    CHECK(mcode_agent_sanitize_title("  \"Fix auth token refresh.\"  \nsecond line", title, sizeof title));
    CHECK_STR(title, "Fix auth token refresh");

    char cmsg[128] = "";
    CHECK(mcode_agent_sanitize_commit_msg("```\nfeat: add worktree support\n```", cmsg, sizeof cmsg));
    CHECK_STR(cmsg, "feat: add worktree support");

    /* 7b. One-shot low-effort resolution across Claude, Codex, and Antigravity */
    {
        mcode_model_catalog cat;
        mcode_model_catalog_init(&cat);
        /* Add a medium-only Codex model and non-low AGY models to test safe fallbacks */
        int ci = cat.count[APP_AGENT_CODEX];
        if (ci < MCODE_MAX_MODELS_PER_AGENT) {
            memset(&cat.items[APP_AGENT_CODEX][ci], 0, sizeof cat.items[APP_AGENT_CODEX][ci]);
            snprintf(cat.items[APP_AGENT_CODEX][ci].id, sizeof cat.items[APP_AGENT_CODEX][ci].id,
                     "codex-med-only");
            snprintf(cat.items[APP_AGENT_CODEX][ci].efforts[0], 24, "medium");
            snprintf(cat.items[APP_AGENT_CODEX][ci].efforts[1], 24, "high");
            cat.items[APP_AGENT_CODEX][ci].effort_count = 2;
            cat.count[APP_AGENT_CODEX]++;
        }
        int ai = cat.count[APP_AGENT_AGY];
        if (ai + 2 <= MCODE_MAX_MODELS_PER_AGENT) {
            memset(&cat.items[APP_AGENT_AGY][ai], 0, sizeof cat.items[APP_AGENT_AGY][ai]);
            snprintf(cat.items[APP_AGENT_AGY][ai].id, sizeof cat.items[APP_AGENT_AGY][ai].id,
                     "gpt-oss-120b-medium");
            snprintf(cat.items[APP_AGENT_AGY][ai].label, sizeof cat.items[APP_AGENT_AGY][ai].label,
                     "GPT-OSS 120B (Medium)");
            memset(&cat.items[APP_AGENT_AGY][ai + 1], 0, sizeof cat.items[APP_AGENT_AGY][ai + 1]);
            snprintf(cat.items[APP_AGENT_AGY][ai + 1].id, sizeof cat.items[APP_AGENT_AGY][ai + 1].id,
                     "gemini-pro-orchestrator-neon");
            snprintf(cat.items[APP_AGENT_AGY][ai + 1].label,
                     sizeof cat.items[APP_AGENT_AGY][ai + 1].label, "Orchestrator (Neon)");
            cat.count[APP_AGENT_AGY] += 2;
        }

        char rm[APP_MODEL_NAME_MAX] = "", re[APP_EFFORT_NAME_MAX] = "";
        /* Claude always keeps model and requests low effort */
        mcode_agent_resolve_one_shot_low_effort(&cat, APP_AGENT_CLAUDE, "opus", rm, sizeof rm, re, sizeof re);
        CHECK_STR(rm, "opus");
        CHECK_STR(re, "low");
        mcode_agent_resolve_one_shot_low_effort(&cat, APP_AGENT_CLAUDE, "", rm, sizeof rm, re, sizeof re);
        CHECK_STR(rm, "");
        CHECK_STR(re, "low");

        /* Codex uses low effort, or lowest supported effort if low is unsupported */
        mcode_agent_resolve_one_shot_low_effort(&cat, APP_AGENT_CODEX, "gpt-5.4", rm, sizeof rm, re, sizeof re);
        CHECK_STR(rm, "gpt-5.4");
        CHECK_STR(re, "low");
        mcode_agent_resolve_one_shot_low_effort(&cat, APP_AGENT_CODEX, "codex-med-only", rm, sizeof rm, re, sizeof re);
        CHECK_STR(rm, "codex-med-only");
        CHECK_STR(re, "medium");

        /* AGY downgrades tiered slugs to -low without emitting conflicting --effort */
        mcode_agent_resolve_one_shot_low_effort(&cat, APP_AGENT_AGY, "gemini-4-neon-high", rm, sizeof rm, re, sizeof re);
        CHECK_STR(rm, "gemini-4-neon-low");
        CHECK_STR(re, "");
        mcode_agent_resolve_one_shot_low_effort(&cat, APP_AGENT_AGY, "gemini-4-neon-xhigh", rm, sizeof rm, re, sizeof re);
        CHECK_STR(rm, "gemini-4-neon-low");
        CHECK_STR(re, "");
        mcode_agent_resolve_one_shot_low_effort(&cat, APP_AGENT_AGY, "claude-opus-5-5-medium", rm, sizeof rm, re, sizeof re);
        CHECK_STR(rm, "claude-opus-5-5-low");
        CHECK_STR(re, "");
        mcode_agent_resolve_one_shot_low_effort(&cat, APP_AGENT_AGY, "gemini-4-neon", rm, sizeof rm, re, sizeof re);
        CHECK_STR(rm, "gemini-4-neon-low");
        CHECK_STR(re, "");
        /* AGY models without -low or without effort tiers stay valid with no --effort flag */
        mcode_agent_resolve_one_shot_low_effort(&cat, APP_AGENT_AGY, "gpt-oss-120b-medium", rm, sizeof rm, re, sizeof re);
        CHECK_STR(rm, "gpt-oss-120b-medium");
        CHECK_STR(re, "");
        mcode_agent_resolve_one_shot_low_effort(&cat, APP_AGENT_AGY, "gemini-pro-orchestrator-neon", rm, sizeof rm, re, sizeof re);
        CHECK_STR(rm, "gemini-pro-orchestrator-neon");
        CHECK_STR(re, "");
        /* AGY default (empty model) passes --effort low */
        mcode_agent_resolve_one_shot_low_effort(&cat, APP_AGENT_AGY, "", rm, sizeof rm, re, sizeof re);
        CHECK_STR(rm, "");
        CHECK_STR(re, "low");
        /* NULL catalog fallback still downgrades explicit high tier to -low */
        mcode_agent_resolve_one_shot_low_effort(NULL, APP_AGENT_AGY, "gemini-4-neon-high", rm, sizeof rm, re, sizeof re);
        CHECK_STR(rm, "gemini-4-neon-low");
        CHECK_STR(re, "");

        mcode_model_catalog_free(&cat);
    }

    /* 7c. Antigravity 1-second launch slot stagger */
    {
        double next_slot = 0.0;
        double t1 = mcode_agent_reserve_agy_launch_slot(&next_slot, 10.0, 1.0);
        double t2 = mcode_agent_reserve_agy_launch_slot(&next_slot, 10.0, 1.0);
        double t3 = mcode_agent_reserve_agy_launch_slot(&next_slot, 10.3, 1.0);
        double t4 = mcode_agent_reserve_agy_launch_slot(&next_slot, 15.0, 1.0);
        CHECK(t1 == 10.0);
        CHECK(t2 == 11.0);
        CHECK(t3 == 12.0);
        CHECK(t4 == 15.0);
        CHECK(next_slot == 16.0);
    }

    /* 8. Benign probe exit classification */
    CHECK(mcode_command_is_benign_probe_exit("rg foo src/", "", 1));
    CHECK(!mcode_command_is_benign_probe_exit("cmake --build build", "error: syntax", 2));

    /* 9. AGY models text parser with CRLF + spinner prefix */
    {
        const char *agy_models =
            "Fetching...\r  gemini-2.5-pro\tGemini 2.5 Pro\r\n"
            "  claude-sonnet-4   Claude Sonnet 4\r\n";
        mcode_model_option aopts[8];
        int an = mcode_agent_parse_agy_models_text(agy_models, aopts, 8);
        CHECK(an == 2);
        if (an == 2) {
            CHECK_STR(aopts[0].id, "gemini-2.5-pro");
            CHECK_STR(aopts[0].label, "Gemini 2.5 Pro");
            CHECK_STR(aopts[1].id, "claude-sonnet-4");
            CHECK_STR(aopts[1].label, "Claude Sonnet 4");
        }
    }

    /* 10. Streaming line parsers: AGY ACP, Claude CTL, Codex RPC (non-clobber tool output) */
    {
        mcode_thread thr;
        memset(&thr, 0, sizeof thr);
        snprintf(thr.id, sizeof thr.id, "t_test");
        thr.agent = APP_AGENT_AGY;
        mcode_turn *turn = mcode_thread_add_turn(&thr, "hello");
        CHECK(turn != NULL);
        const char *agy_q =
            "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"session/ask_user\","
            "\"params\":{\"question\":\"Pick a test framework\",\"options\":[\"CTest\",\"Catch2\"]}}";
        mcode_agent_parse_line_for_test(APP_AGENT_AGY, &thr, turn, agy_q, false);
        CHECK(thr.pending_question.active);
        CHECK(thr.pending_question.count == 1);
        CHECK_STR(thr.pending_question.items[0].question, "Pick a test framework");
        CHECK(thr.pending_question.items[0].option_count == 2);
        CHECK_STR(thr.pending_question.items[0].options[0].label, "CTest");
        mcode_thread_free(&thr);
    }

    /* 10b. AGY ACP elicitation/create form schema + ask_question tool detail */
    {
        mcode_thread thr;
        memset(&thr, 0, sizeof thr);
        snprintf(thr.id, sizeof thr.id, "t_agy_elicit");
        thr.agent = APP_AGENT_AGY;
        mcode_turn *turn = mcode_thread_add_turn(&thr, "recommend options");
        CHECK(turn != NULL);
        const char *tc_line =
            "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s1\","
            "\"update\":{\"sessionUpdate\":\"tool_call\",\"toolCallId\":\"call_q1\","
            "\"name\":\"ask_question\",\"title\":\"Run ask_question\",\"status\":\"in_progress\","
            "\"rawInput\":{\"questions\":[{\"question\":\"Which direction?\",\"is_multi_select\":false,"
            "\"options\":[\"Mini-app\",\"Landing page\"]}]}}}}";
        mcode_agent_parse_line_for_test(APP_AGENT_AGY, &thr, turn, tc_line, false);
        CHECK(turn->block_count == 1);
        CHECK_STR(turn->blocks[0].tool_detail, "Which direction?");

        const char *elicit_line =
            "{\"jsonrpc\":\"2.0\",\"id\":\"1\",\"method\":\"elicitation/create\",\"params\":{"
            "\"sessionId\":\"s1\",\"toolCallId\":\"call_q1\",\"mode\":\"form\","
            "\"message\":\"The agent has 2 questions.\",\"requestedSchema\":{\"type\":\"object\","
            "\"properties\":{"
            "\"q1\":{\"type\":\"string\",\"title\":\"Which direction?\","
            "\"oneOf\":[{\"const\":\"1\",\"title\":\"Mini-app\"},{\"const\":\"2\",\"title\":\"Landing page\"}]},"
            "\"q1_other\":{\"type\":\"string\",\"title\":\"Other\"},"
            "\"q2\":{\"type\":\"array\",\"title\":\"Extra features?\","
            "\"items\":{\"anyOf\":[{\"const\":\"1\",\"title\":\"Dark mode\"},{\"const\":\"2\",\"title\":\"Tests\"}]}},"
            "\"q2_other\":{\"type\":\"string\",\"title\":\"Other\"},"
            "\"confirm\":{\"type\":\"boolean\",\"title\":\"Create commit?\"},"
            "\"retries\":{\"type\":\"integer\",\"title\":\"Retry count\"}"
            "}}}}";
        mcode_agent_parse_line_for_test(APP_AGENT_AGY, &thr, turn, elicit_line, false);
        CHECK(thr.pending_question.active);
        CHECK(thr.pending_question.count == 4);
        CHECK_STR(thr.pending_question.items[0].id, "q1");
        CHECK_STR(thr.pending_question.items[0].other_id, "q1_other");
        CHECK_STR(thr.pending_question.items[0].question, "Which direction?");
        CHECK(!thr.pending_question.items[0].multi_select);
        CHECK(thr.pending_question.items[0].allow_other);
        CHECK(thr.pending_question.items[0].option_count == 2);
        CHECK_STR(thr.pending_question.items[0].options[0].label, "Mini-app");
        CHECK_STR(thr.pending_question.items[0].options[0].value, "1");
        CHECK_STR(thr.pending_question.items[0].options[1].value, "2");
        CHECK_STR(thr.pending_question.items[1].id, "q2");
        CHECK_STR(thr.pending_question.items[1].other_id, "q2_other");
        CHECK(thr.pending_question.items[1].multi_select);
        CHECK(thr.pending_question.items[1].allow_other);
        CHECK(thr.pending_question.items[1].option_count == 2);
        CHECK_STR(thr.pending_question.items[1].options[1].label, "Tests");
        CHECK_STR(thr.pending_question.items[1].options[1].value, "2");
        CHECK(thr.pending_question.items[2].value_kind == MCODE_QVAL_BOOL);
        CHECK(thr.pending_question.items[2].option_count == 2);
        CHECK_STR(thr.pending_question.items[2].options[0].value, "true");
        CHECK(!thr.pending_question.items[2].allow_other);
        CHECK(thr.pending_question.items[3].value_kind == MCODE_QVAL_INT);
        CHECK(thr.pending_question.items[3].allow_other);

        /* Non-form mode must not activate the form question card */
        memset(&thr.pending_question, 0, sizeof thr.pending_question);
        const char *url_elicit =
            "{\"jsonrpc\":\"2.0\",\"id\":\"2\",\"method\":\"elicitation/create\","
            "\"params\":{\"mode\":\"url\",\"url\":\"https://example.com\"}}";
        mcode_agent_parse_line_for_test(APP_AGENT_AGY, &thr, turn, url_elicit, false);
        CHECK(!thr.pending_question.active);
        mcode_thread_free(&thr);
    }

    /* 10b2. AGY ACP thinking blocks finalize when tools/text/new thinking arrive */
    {
        mcode_thread thr;
        memset(&thr, 0, sizeof thr);
        snprintf(thr.id, sizeof thr.id, "t_agy_thinking");
        thr.agent = APP_AGENT_AGY;
        mcode_turn *turn = mcode_thread_add_turn(&thr, "investigate store race");
        CHECK(turn != NULL);
        turn->running = true;

        const char *th1 =
            "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s1\","
            "\"update\":{\"sessionUpdate\":\"agent_thought_chunk\","
            "\"content\":{\"type\":\"text\",\"text\":\"Checking storage persistence layer.\"}}}}";
        const char *tc1 =
            "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s1\","
            "\"update\":{\"sessionUpdate\":\"tool_call\",\"toolCallId\":\"call_r1\","
            "\"name\":\"read_file\",\"title\":\"Read mcode_store.c\",\"status\":\"in_progress\","
            "\"rawInput\":{\"Path\":\"src/mcode/mcode_store.c\"}}}}";
        const char *th2 =
            "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s1\","
            "\"update\":{\"sessionUpdate\":\"agent_thought_chunk\","
            "\"content\":{\"type\":\"text\",\"text\":\"Found concurrent write conflict.\"}}}}";
        const char *tc1_upd =
            "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s1\","
            "\"update\":{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"call_r1\","
            "\"status\":\"completed\",\"rawOutput\":\"ok\"}}}";
        const char *tc2 =
            "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s1\","
            "\"update\":{\"sessionUpdate\":\"tool_call\",\"toolCallId\":\"call_c2\","
            "\"name\":\"run_command\",\"title\":\"Run tests\",\"status\":\"completed\","
            "\"rawInput\":{\"CommandLine\":\"ctest\"},\"rawOutput\":\"pass\"}}}";
        const char *th3 =
            "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s1\","
            "\"update\":{\"sessionUpdate\":\"agent_thought_chunk\","
            "\"content\":{\"type\":\"text\",\"text\":\"Preparing final atomic write fix.\"}}}}";
        const char *msg =
            "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s1\","
            "\"update\":{\"sessionUpdate\":\"agent_message_chunk\","
            "\"content\":{\"type\":\"text\",\"text\":\"Fixed the race condition.\"}}}}";

        mcode_agent_parse_line_for_test(APP_AGENT_AGY, &thr, turn, th1, false);
        CHECK(turn->block_count == 1);
        CHECK(turn->blocks[0].kind == MCODE_BLOCK_REASONING && turn->blocks[0].thinking);

        mcode_agent_parse_line_for_test(APP_AGENT_AGY, &thr, turn, tc1, false);
        CHECK(turn->block_count == 2);
        CHECK(!turn->blocks[0].thinking);
        CHECK(turn->blocks[1].kind == MCODE_BLOCK_TOOL);

        mcode_agent_parse_line_for_test(APP_AGENT_AGY, &thr, turn, th2, false);
        CHECK(turn->block_count == 3);
        CHECK(!turn->blocks[0].thinking);
        CHECK(turn->blocks[2].kind == MCODE_BLOCK_REASONING && turn->blocks[2].thinking);

        /* Updating an earlier tool must not kill the newer active thinking block. */
        mcode_agent_parse_line_for_test(APP_AGENT_AGY, &thr, turn, tc1_upd, false);
        CHECK(turn->block_count == 3);
        CHECK(turn->blocks[2].thinking);

        mcode_agent_parse_line_for_test(APP_AGENT_AGY, &thr, turn, tc2, false);
        CHECK(turn->block_count == 4);
        CHECK(!turn->blocks[2].thinking);

        mcode_agent_parse_line_for_test(APP_AGENT_AGY, &thr, turn, th3, false);
        CHECK(turn->block_count == 5);
        CHECK(!turn->blocks[0].thinking);
        CHECK(!turn->blocks[2].thinking);
        CHECK(turn->blocks[4].kind == MCODE_BLOCK_REASONING && turn->blocks[4].thinking);

        mcode_agent_parse_line_for_test(APP_AGENT_AGY, &thr, turn, msg, false);
        CHECK(turn->block_count == 6);
        CHECK(!turn->blocks[4].thinking);
        mcode_thread_free(&thr);
    }

    /* 10c. Codex request_user_input_async (agentMessage with delivery="async" & questions) */
    {
        mcode_thread thr;
        memset(&thr, 0, sizeof thr);
        snprintf(thr.id, sizeof thr.id, "t_codex_async_q");
        thr.agent = APP_AGENT_CODEX;
        mcode_turn *turn = mcode_thread_add_turn(&thr, "open all ports");
        CHECK(turn != NULL);
        turn->running = true;

        const char *async_msg =
            "{\"jsonrpc\":\"2.0\",\"method\":\"item/completed\",\"params\":{\"item\":{"
            "\"type\":\"agentMessage\",\"id\":\"call_95f444\",\"phase\":\"final_answer\","
            "\"delivery\":\"async\","
            "\"text\":\"The server firewall already allows all ports. Do you also want every SSH tunnel accessible publicly?\\n- Yes, expose all SSH tunnels\\n- Only allow traffic through the firewall\","
            "\"questions\":[{\"title\":\"The server firewall already allows all ports. Do you also want every SSH tunnel accessible publicly?\","
            "\"options\":[\"Yes, expose all SSH tunnels\",\"Only allow traffic through the firewall\"]}]}}}";
        mcode_agent_parse_line_for_test(APP_AGENT_CODEX, &thr, turn, async_msg, false);
        CHECK(thr.pending_question.active);
        CHECK(thr.pending_question.is_async);
        CHECK(thr.pending_question.count == 1);
        CHECK_STR(thr.pending_question.items[0].question,
                  "The server firewall already allows all ports. Do you also want every SSH tunnel accessible publicly?");
        CHECK(thr.pending_question.items[0].option_count == 2);
        CHECK_STR(thr.pending_question.items[0].options[0].label, "Yes, expose all SSH tunnels");
        CHECK_STR(thr.pending_question.items[0].options[1].label, "Only allow traffic through the firewall");
        CHECK(thr.pending_question.items[0].selected_mask == 1u);
        CHECK(thr.pending_question.items[0].allow_other);
        /* Fallback markdown text must not be duplicated into chat blocks */
        CHECK(turn->block_count == 0);

        /* Format single-question answer (selected option, then custom text override) */
        mcode_str fmt;
        mcode_str_init(&fmt);
        CHECK(mcode_question_format_answers(&thr.pending_question, &fmt));
        CHECK_STR(mcode_str_cstr(&fmt), "Yes, expose all SSH tunnels");

        thr.pending_question.items[0].selected_mask = 0;
        snprintf(thr.pending_question.items[0].other_text,
                 sizeof thr.pending_question.items[0].other_text, "  Only port 8006  ");
        CHECK(mcode_question_format_answers(&thr.pending_question, &fmt));
        CHECK_STR(mcode_str_cstr(&fmt), "Only port 8006");

        /* Clean turn completion must NOT clear unanswered async question */
        const char *done_line =
            "{\"jsonrpc\":\"2.0\",\"method\":\"turn/completed\","
            "\"params\":{\"turn\":{\"id\":\"t1\",\"status\":\"completed\"}}}";
        mcode_agent_parse_line_for_test(APP_AGENT_CODEX, &thr, turn, done_line, false);
        CHECK(thr.pending_question.active && thr.pending_question.is_async);

        /* Multi-question async payload (with one free-text-only question) formats Q+A pairs */
        const char *multi_msg =
            "{\"jsonrpc\":\"2.0\",\"method\":\"item/completed\",\"params\":{\"item\":{"
            "\"type\":\"agentMessage\",\"id\":\"call_multi\",\"delivery\":\"async\","
            "\"text\":\"fallback\","
            "\"questions\":["
            "{\"title\":\"Expose SSH tunnels?\",\"options\":[\"Yes\",\"No\"]},"
            "{\"title\":\"Custom note?\"}"
            "]}}}";
        mcode_agent_parse_line_for_test(APP_AGENT_CODEX, &thr, turn, multi_msg, false);
        CHECK(thr.pending_question.active && thr.pending_question.is_async);
        CHECK(thr.pending_question.count == 2);
        CHECK(thr.pending_question.items[0].selected_mask == 1u);
        CHECK(thr.pending_question.items[1].option_count == 0);
        CHECK(thr.pending_question.items[1].selected_mask == 0u);
        CHECK(thr.pending_question.items[1].allow_other);
        thr.pending_question.items[0].selected_mask = 2u;
        snprintf(thr.pending_question.items[1].other_text,
                 sizeof thr.pending_question.items[1].other_text, "Keep port 22 only");
        CHECK(mcode_question_format_answers(&thr.pending_question, &fmt));
        CHECK_STR(mcode_str_cstr(&fmt), "Expose SSH tunnels?\nNo\n\nCustom note?\nKeep port 22 only");
        mcode_str_free(&fmt);
        mcode_thread_free(&thr);
    }

    {
        mcode_thread thr;
        memset(&thr, 0, sizeof thr);
        snprintf(thr.id, sizeof thr.id, "t_claude");
        thr.agent = APP_AGENT_CLAUDE;
        mcode_turn *turn = mcode_thread_add_turn(&thr, "run");
        CHECK(turn != NULL);
        mcode_agent_parse_line_for_test(
            APP_AGENT_CLAUDE, &thr, turn,
            "{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"Done.\"}]}}",
            false);
        CHECK(turn->block_count >= 1);
        CHECK_STR(mcode_str_cstr(&turn->blocks[0].text), "Done.");
        mcode_thread_free(&thr);
    }

    {
        mcode_thread thr;
        memset(&thr, 0, sizeof thr);
        snprintf(thr.id, sizeof thr.id, "t_codex");
        thr.agent = APP_AGENT_CODEX;
        mcode_turn *turn = mcode_thread_add_turn(&thr, "check");
        CHECK(turn != NULL);
        mcode_agent_parse_line_for_test(
            APP_AGENT_CODEX, &thr, turn,
            "{\"jsonrpc\":\"2.0\",\"method\":\"item/started\",\"params\":{\"item\":{\"id\":\"c1\",\"type\":\"commandExecution\",\"command\":\"echo hi\"}}}",
            false);
        mcode_agent_parse_line_for_test(
            APP_AGENT_CODEX, &thr, turn,
            "{\"jsonrpc\":\"2.0\",\"method\":\"item/commandExecution/outputDelta\",\"params\":{\"itemId\":\"c1\",\"delta\":\"streamed output\\n\"}}",
            false);
        /* Completion with empty aggregatedOutput must preserve streamed output */
        mcode_agent_parse_line_for_test(
            APP_AGENT_CODEX, &thr, turn,
            "{\"jsonrpc\":\"2.0\",\"method\":\"item/completed\",\"params\":{\"item\":{\"id\":\"c1\",\"type\":\"commandExecution\",\"aggregatedOutput\":\"\",\"exitCode\":0}}}",
            false);
        CHECK(turn->block_count >= 1);
        if (turn->block_count >= 1) {
            CHECK(strstr(mcode_str_cstr(&turn->blocks[0].output), "streamed output") != NULL);
        }
        mcode_thread_free(&thr);
    }
}

static void test_cli_updates_helpers(void) {
    char ver[64] = "";
    CHECK(mcode_cli_extract_version("2.1.45 (Claude Code)", ver, sizeof ver));
    CHECK_STR(ver, "2.1.45");
    CHECK(mcode_cli_extract_version("codex-cli v0.42.0-beta.1", ver, sizeof ver));
    CHECK_STR(ver, "0.42.0-beta.1");

    char tag[64] = "";
    CHECK(mcode_cli_parse_release_redirect(
        "https://github.com/openai/codex/releases/tag/rust-v0.45.0",
        tag, sizeof tag, ver, sizeof ver));
    CHECK_STR(tag, "rust-v0.45.0");
    CHECK_STR(ver, "0.45.0");

    char cmd[256] = "";
    mcode_cli_format_update_cmd(APP_AGENT_CLAUDE, "/opt/homebrew/bin/claude",
                                "/opt/homebrew/Cellar/claude/1.0/bin/claude", cmd, sizeof cmd);
    CHECK(cmd[0] != '\0');

    /* Windows backslash paths normalize properly for bun / pnpm detection */
    cmd[0] = '\0';
    mcode_cli_format_update_cmd(APP_AGENT_CODEX, "C:\\Users\\dev\\.bun\\bin\\codex.exe",
                                NULL, cmd, sizeof cmd);
    CHECK(strstr(cmd, "bun") != NULL);
    cmd[0] = '\0';
    mcode_cli_format_update_cmd(APP_AGENT_CODEX, "C:\\Users\\dev\\AppData\\Local\\pnpm\\codex.cmd",
                                NULL, cmd, sizeof cmd);
    CHECK(strstr(cmd, "pnpm") != NULL);

    /* Fresh-install plan detection for every provider + invalid agent guard */
    {
        mcode_cli_install_plan cl_plan, cx_plan, ag_plan, bad_plan;
        mcode_cli_detect_install_plan(APP_AGENT_CLAUDE, &cl_plan);
        mcode_cli_detect_install_plan(APP_AGENT_CODEX, &cx_plan);
        mcode_cli_detect_install_plan(APP_AGENT_AGY, &ag_plan);
        mcode_cli_detect_install_plan(APP_AGENT_COUNT, &bad_plan);

        CHECK(cl_plan.cmd_display[0] != '\0' && strstr(cl_plan.docs_url, "claude.ai") != NULL);
        CHECK(cx_plan.cmd_display[0] != '\0' && strstr(cx_plan.docs_url, "codex") != NULL);
        CHECK(ag_plan.cmd_display[0] != '\0' && strstr(ag_plan.docs_url, "antigravity.google") != NULL);
        CHECK(bad_plan.cmd_display[0] == '\0' && !bad_plan.can_run_direct);
    }

    /* Uninitialized zeroed mcode_cli_updates handles all public APIs safely */
    mcode_cli_updates uninit;
    memset(&uninit, 0, sizeof uninit);
    mcode_cli_updates_snapshot snap;
    mcode_cli_updates_snapshot_get(&uninit, &snap);
    CHECK(snap.available_count == 0 && snap.updating_count == 0 && snap.installing_count == 0);
    CHECK(mcode_cli_updates_available_count(&uninit) == 0);
    CHECK(!mcode_cli_updates_is_busy(&uninit));
    CHECK(!mcode_cli_updates_poll(&uninit, NULL));
    CHECK(!mcode_cli_updates_start_fresh_install(&uninit, NULL, APP_AGENT_CLAUDE));
    CHECK(!mcode_cli_updates_start_fresh_install(&uninit, NULL, APP_AGENT_COUNT));
    mcode_cli_updates_begin_shutdown(&uninit);
    mcode_cli_updates_free(&uninit);
}

static bool file_has_sqlite_header(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char hdr[16];
    size_t n = fread(hdr, 1, sizeof hdr, f);
    fclose(f);
    return n == sizeof hdr && memcmp(hdr, "SQLite format 3\0", 16) == 0;
}

static void test_store_sqlite(void) {
    char dir[MCODE_PATH_MAX];
    make_temp_dir(dir, sizeof dir, "store");
    char state_path[MCODE_PATH_MAX];
    snprintf(state_path, sizeof state_path, "%s/mcode.db", dir);

    /* Create store with project + thread + 2 turns, save to SQLite */
    mcode_store s1;
    mcode_store_init(&s1);
    s1.sidebar_ratio = 0.25f;
    s1.show_terminal_panel = true;
    mcode_project *p = mcode_store_add_project(&s1, dir, "DemoProj");
    CHECK(p != NULL);
    snprintf(p->custom_instructions, sizeof p->custom_instructions, "Use C99.");
    snprintf(p->env_vars, sizeof p->env_vars, "FOO=bar");
    snprintf(p->mcp_config_path, sizeof p->mcp_config_path, "/tmp/mcp.json");
    snprintf(p->android_sign_store_path, sizeof p->android_sign_store_path, "/keys/upload.jks");
    snprintf(p->android_sign_store_pass, sizeof p->android_sign_store_pass, "store\"pw\\1");
    snprintf(p->android_sign_key_alias, sizeof p->android_sign_key_alias, "upload");
    snprintf(p->android_sign_key_pass, sizeof p->android_sign_key_pass, "keypw123");

    mcode_thread *t = mcode_store_add_thread(&s1, p, "Initial Thread",
                                             APP_AGENT_CLAUDE, "sonnet", false, dir, "main");
    CHECK(t != NULL);
    t->scroll_y = 142.5f;
    t->has_scroll_y = true;
    mcode_turn *t0 = mcode_thread_add_turn(t, "Explain main.c");
    mcode_block *b0 = mcode_turn_add_block(t0, MCODE_BLOCK_TEXT);
    mcode_str_set(&b0->text, "main.c initializes CUI.");
    snprintf(t0->checkpoint_tree, sizeof t0->checkpoint_tree, "deadbeef1234567890deadbeef1234567890dead");
    t0->input_tokens = 1200;
    t0->output_tokens = 350;
    t0->cost_usd = 0.0125;

    mcode_turn *t1 = mcode_thread_add_turn(t, "Add tests");
    mcode_block *b1 = mcode_turn_add_block(t1, MCODE_BLOCK_TEXT);
    mcode_str_set(&b1->text, "Added tests/mcode_tests.c.");

    CHECK(mcode_store_save(&s1, state_path));
    CHECK(!t->turns_dirty);
    CHECK(file_has_sqlite_header(state_path));

    /* Ensure no legacy split thread JSON file was created */
    char thr_file[MCODE_PATH_MAX];
    snprintf(thr_file, sizeof thr_file, "%s/threads/%s.json", dir, t->id);
    FILE *tf = fopen(thr_file, "rb");
    CHECK(tf == NULL);
    if (tf) fclose(tf);

    /* Reload into fresh store (while s1 still holds WAL handle) and verify roundtrip */
    mcode_store s2;
    mcode_store_init(&s2);
    CHECK(mcode_store_load(&s2, state_path));
    CHECK(s2.show_terminal_panel);
    CHECK(s2.sidebar_ratio > 0.24f && s2.sidebar_ratio < 0.26f);
    CHECK(s2.project_count == 1);
    CHECK_STR(s2.projects[0].custom_instructions, "Use C99.");
    CHECK_STR(s2.projects[0].env_vars, "FOO=bar");
    CHECK_STR(s2.projects[0].mcp_config_path, "/tmp/mcp.json");
    CHECK_STR(s2.projects[0].android_sign_store_path, "/keys/upload.jks");
    CHECK_STR(s2.projects[0].android_sign_store_pass, "store\"pw\\1");
    CHECK_STR(s2.projects[0].android_sign_key_alias, "upload");
    CHECK_STR(s2.projects[0].android_sign_key_pass, "keypw123");
    CHECK(s2.thread_count == 1);
    CHECK(!s2.threads[0].turns_dirty);
    CHECK(s2.threads[0].has_scroll_y && s2.threads[0].scroll_y > 142.0f && s2.threads[0].scroll_y < 143.0f);
    CHECK(s2.threads[0].turn_count == 2);
    CHECK(s2.threads[0].turns[0].input_tokens == 1200);
    CHECK(s2.threads[0].turns[0].output_tokens == 350);
    CHECK_STR(mcode_str_cstr(&s2.threads[0].turns[0].prompt), "Explain main.c");
    CHECK_STR(s2.threads[0].turns[0].checkpoint_tree, "deadbeef1234567890deadbeef1234567890dead");
    CHECK_STR(mcode_str_cstr(&s2.threads[0].turns[1].blocks[0].text), "Added tests/mcode_tests.c.");

    /* Metadata-only update (turns_dirty == false) must preserve existing turns in SQLite */
    snprintf(s2.threads[0].title, sizeof s2.threads[0].title, "Renamed Thread");
    CHECK(!s2.threads[0].turns_dirty);
    CHECK(mcode_store_save(&s2, state_path));
    {
        mcode_store s_check;
        mcode_store_init(&s_check);
        CHECK(mcode_store_load(&s_check, state_path));
        CHECK(s_check.thread_count == 1);
        CHECK_STR(s_check.threads[0].title, "Renamed Thread");
        CHECK(s_check.threads[0].turn_count == 2);
        CHECK_STR(mcode_str_cstr(&s_check.threads[0].turns[1].blocks[0].text), "Added tests/mcode_tests.c.");
        mcode_store_free(&s_check);
    }

    /* Fork up to first turn only */
    mcode_thread *forked = mcode_store_fork_thread(&s2, &s2.threads[0], 1, "Forked");
    CHECK(forked != NULL);
    CHECK(forked->turn_count == 1);
    CHECK(forked->session_id[0] == '\0');
    CHECK_STR(forked->title, "Forked");

    /* Markdown export */
    char *md = mcode_store_export_thread_markdown(&s2.threads[0], &s2.projects[0]);
    CHECK(md != NULL);
    if (md) {
        CHECK(strstr(md, "Renamed Thread") != NULL);
        CHECK(strstr(md, "Explain main.c") != NULL);
        CHECK(strstr(md, "Added tests/mcode_tests.c.") != NULL);
        free(md);
    }

    /* Truncate turns and persist */
    mcode_store_truncate_turns(&s2.threads[0], 1);
    CHECK(s2.threads[0].turn_count == 1);
    CHECK(s2.threads[0].turns_dirty);
    CHECK(mcode_store_save(&s2, state_path));

    /* Remove original thread and persist -> deleted thread & turns removed in SQLite */
    char tid_copy[MCODE_ID_MAX];
    snprintf(tid_copy, sizeof tid_copy, "%s", s2.threads[0].id);
    CHECK(mcode_store_remove_thread(&s2, tid_copy));
    CHECK(mcode_store_save(&s2, state_path));

    {
        mcode_store s3;
        mcode_store_init(&s3);
        CHECK(mcode_store_load(&s3, state_path));
        CHECK(s3.thread_count == 1);
        CHECK_STR(s3.threads[0].title, "Forked");
        CHECK(s3.threads[0].turn_count == 1);
        CHECK(mcode_store_find_thread(&s3, tid_copy) == NULL);
        mcode_store_free(&s3);
    }

    mcode_store_free(&s1);
    mcode_store_free(&s2);

    /* Non-SQLite file or directory at DB path must fail safely without clobbering */
    {
        char bdir[MCODE_PATH_MAX], bad_db[MCODE_PATH_MAX];
        make_temp_dir(bdir, sizeof bdir, "storebad");
        snprintf(bad_db, sizeof bad_db, "%s/mcode.db", bdir);
        FILE *bf = fopen(bad_db, "wb");
        CHECK(bf != NULL);
        if (bf) { fputs("not-a-sqlite-db", bf); fclose(bf); }

        mcode_store sb;
        mcode_store_init(&sb);
        CHECK(!mcode_store_load(&sb, bad_db));
        CHECK(!mcode_store_save(&sb, bad_db));
        CHECK(!mcode_store_load(&sb, bdir));
        CHECK(!mcode_store_save(&sb, bdir));
        mcode_store_free(&sb);
    }
}

static void test_store_pagination_lazy_fts_and_usage(void) {
    char dir[MCODE_PATH_MAX], db_path[MCODE_PATH_MAX];
    make_temp_dir(dir, sizeof dir, "store_scale");
    snprintf(db_path, sizeof db_path, "%s/mcode.db", dir);

    const int N_OPEN = 130;
    const int N_SETTLED = 65;
    int64_t now_ep = mcode_now_epoch();
    int64_t today_start = now_ep - 3600;
    int64_t week_start = now_ep - 6 * 86400;

    char proj_id[MCODE_ID_MAX] = "";
    char open_tid_7[MCODE_ID_MAX] = "";
    char open_tid_10[MCODE_ID_MAX] = "";
    char open_tid_newest[MCODE_ID_MAX] = "";

    {
        mcode_store s;
        mcode_store_init(&s);
        mcode_project *p = mcode_store_add_project(&s, dir, "ScaleProj");
        CHECK(p != NULL);
        if (p) snprintf(proj_id, sizeof proj_id, "%s", p->id);

        for (int i = 0; i < N_OPEN; ++i) {
            char title[64], prompt[96], reply[96];
            snprintf(title, sizeof title, "Open Task %03d", i);
            snprintf(prompt, sizeof prompt, "Investigate UNIQUE_NEEDLE_THREAD_%03d please", i);
            snprintf(reply, sizeof reply, "Resolved alpha_marker_%03d cleanly", i);
            mcode_thread *t = mcode_store_add_thread(&s, p, title, APP_AGENT_CLAUDE,
                                                     "sonnet", false, dir, "main");
            CHECK(t != NULL);
            if (!t) break;
            if (i == 7) snprintf(open_tid_7, sizeof open_tid_7, "%s", t->id);
            if (i == 10) snprintf(open_tid_10, sizeof open_tid_10, "%s", t->id);
            if (i == N_OPEN - 1) snprintf(open_tid_newest, sizeof open_tid_newest, "%s", t->id);
            mcode_turn *tr = mcode_thread_add_turn(t, prompt);
            tr->created_at = (i < 50) ? (week_start - 86400) : now_ep;
            tr->input_tokens = 100;
            tr->output_tokens = 50;
            tr->cost_usd = 0.01;
            tr->failed = (i == 10);
            mcode_block *b = mcode_turn_add_block(tr, MCODE_BLOCK_TEXT);
            mcode_str_set(&b->text, reply);
        }

        for (int i = 0; i < N_SETTLED; ++i) {
            char title[64], prompt[96];
            snprintf(title, sizeof title, "Settled Task %03d", i);
            snprintf(prompt, sizeof prompt, "Archived SETTLED_TOKEN_%03d", i);
            mcode_thread *t = mcode_store_add_thread(&s, p, title, APP_AGENT_CODEX,
                                                     "gpt-5", false, dir, "main");
            CHECK(t != NULL);
            if (!t) break;
            t->state = MCODE_THREAD_SETTLED;
            mcode_turn *tr = mcode_thread_add_turn(t, prompt);
            tr->created_at = now_ep;
            tr->input_tokens = 200;
            tr->output_tokens = 100;
            tr->cost_usd = 0.02;
            mcode_block *b = mcode_turn_add_block(tr, MCODE_BLOCK_TEXT);
            mcode_str_set(&b->text, "archived reply");
        }

        snprintf(s.selected_thread_id, sizeof s.selected_thread_id, "%s", open_tid_newest);
        CHECK(mcode_store_save(&s, db_path));
        mcode_store_free(&s);
    }

    /* 1. Reload verifies only page 1 loaded + lazy turns */
    mcode_store s;
    mcode_store_init(&s);
    CHECK(mcode_store_load(&s, db_path));
    CHECK(s.thread_count == MCODE_THREADS_PAGE_SIZE * 2);
    CHECK(mcode_store_project_unloaded_open_count(&s, proj_id) == N_OPEN - MCODE_THREADS_PAGE_SIZE);
    CHECK(mcode_store_unloaded_settled_count(&s) == N_SETTLED - MCODE_THREADS_PAGE_SIZE);
    CHECK(mcode_store_find_thread(&s, open_tid_7) == NULL); /* Still unloaded on page 3 */

    mcode_thread *sel = mcode_store_selected_thread(&s);
    CHECK(sel != NULL && sel->turns_loaded && sel->turn_count == 1);
    int loaded_turn_threads = 0;
    for (int i = 0; i < s.thread_count; ++i) {
        if (s.threads[i].turns_loaded) ++loaded_turn_threads;
        CHECK(mcode_thread_turn_count(&s.threads[i]) == 1);
    }
    CHECK(loaded_turn_threads == 1); /* Only selected thread hydrated on startup */

    /* 2. Save after metadata edit + deleting one loaded thread must preserve all unloaded DB threads */
    char victim_id[MCODE_ID_MAX] = "";
    for (int i = 0; i < s.thread_count; ++i) {
        if (s.threads[i].state != MCODE_THREAD_SETTLED &&
            strcmp(s.threads[i].id, open_tid_newest) != 0) {
            snprintf(victim_id, sizeof victim_id, "%s", s.threads[i].id);
            break;
        }
    }
    CHECK(victim_id[0] != '\0');
    CHECK(mcode_store_remove_thread(&s, victim_id));
    snprintf(mcode_store_selected_thread(&s)->title, MCODE_NAME_MAX, "Newest Renamed");
    CHECK(mcode_store_save(&s, db_path));
    CHECK(mcode_store_project_unloaded_open_count(&s, proj_id) == N_OPEN - MCODE_THREADS_PAGE_SIZE);

    /* 3. FTS5 search finds unloaded thread #7 on page 3 and hydrates header only */
    char hits[32][MCODE_ID_MAX];
    int nhits = mcode_store_search_threads(&s, "UNIQUE_NEEDLE_THREAD_007", hits, 32);
    CHECK(nhits == 1 && strcmp(hits[0], open_tid_7) == 0);
    mcode_thread *t7 = mcode_store_find_thread(&s, open_tid_7);
    CHECK(t7 != NULL && !t7->turns_loaded && mcode_thread_turn_count(t7) == 1);
    CHECK(mcode_store_ensure_turns_loaded(&s, t7));
    CHECK(t7->turns_loaded && t7->turn_count == 1);
    CHECK(strstr(mcode_str_cstr(&t7->turns[0].blocks[0].text), "alpha_marker_007") != NULL);

    /* FTS5 handles punctuation-heavy / malformed user queries safely */
    CHECK(mcode_store_search_threads(&s, "\"\" --- +++ ()", hits, 32) == 0);
    CHECK(mcode_store_search_threads(&s, "alpha_marker_010", hits, 32) == 1);
    mcode_thread *t10 = mcode_store_find_thread(&s, open_tid_10);
    CHECK(t10 != NULL && mcode_thread_last_failed(t10));

    /* 4. Usage totals via SQLite include ALL unloaded threads + unsaved dirty turns */
    mcode_turn *extra = mcode_thread_add_turn(mcode_store_selected_thread(&s), "Live dirty turn");
    extra->created_at = now_ep;
    extra->input_tokens = 77;
    extra->output_tokens = 23;
    extra->cost_usd = 0.05;
    mcode_usage_totals totals;
    CHECK(mcode_store_query_usage_totals(&s, today_start, week_start, &totals));
    int expected_total_turns = (N_OPEN - 1) + N_SETTLED + 1; /* -1 deleted, +1 dirty */
    CHECK(totals.scopes[2].total.turns == expected_total_turns);
    CHECK(totals.scopes[2].total.threads == (N_OPEN - 1) + N_SETTLED);
    CHECK(totals.scopes[2].by_agent[APP_AGENT_CODEX].turns == N_SETTLED);
    CHECK(totals.scopes[2].by_agent[APP_AGENT_CLAUDE].turns == N_OPEN);

    /* 5. Paginated load_more drains remaining open & settled pages without duplicates */
    int added1 = mcode_store_load_more_project_threads(&s, proj_id, MCODE_THREADS_PAGE_SIZE);
    CHECK(added1 == MCODE_THREADS_PAGE_SIZE);
    int added2 = mcode_store_load_more_project_threads(&s, proj_id, MCODE_THREADS_PAGE_SIZE);
    CHECK(added2 > 0);
    CHECK(mcode_store_project_unloaded_open_count(&s, proj_id) == 0);
    CHECK(mcode_store_load_more_project_threads(&s, proj_id, MCODE_THREADS_PAGE_SIZE) == 0);

    int added_s = mcode_store_load_more_settled_threads(&s, MCODE_THREADS_PAGE_SIZE);
    CHECK(added_s == N_SETTLED - MCODE_THREADS_PAGE_SIZE);
    CHECK(mcode_store_unloaded_settled_count(&s) == 0);
    CHECK(s.thread_count == (N_OPEN - 1) + N_SETTLED);

    /* 6. LRU cold-turn eviction keeps hydrated turn threads bounded */
    CHECK(mcode_store_save(&s, db_path));
    for (int i = 0; i < 45 && i < s.thread_count; ++i) {
        CHECK(mcode_store_ensure_turns_loaded(&s, &s.threads[i]));
    }
    int hydrated_after = 0;
    for (int i = 0; i < s.thread_count; ++i) {
        if (s.threads[i].turns_loaded) ++hydrated_after;
    }
    CHECK(hydrated_after <= MCODE_MAX_LOADED_TURN_THREADS);
    /* Re-hydrating an evicted thread works seamlessly */
    CHECK(mcode_store_ensure_turns_loaded(&s, &s.threads[0]));
    CHECK(s.threads[0].turns_loaded && s.threads[0].turn_count == 1);

    /* 7. Project-name matches rank ahead of thread-only matches in FTS5 results */
    {
        mcode_project *p_match = mcode_store_add_project(&s, "/tmp/proj_nebula", "Nebula");
        char pid_match[MCODE_ID_MAX] = "";
        if (p_match) snprintf(pid_match, sizeof pid_match, "%s", p_match->id);
        mcode_project *p_other = mcode_store_add_project(&s, "/tmp/proj_other", "Other");
        char pid_other[MCODE_ID_MAX] = "";
        if (p_other) snprintf(pid_other, sizeof pid_other, "%s", p_other->id);
        CHECK(pid_match[0] && pid_other[0]);
        mcode_thread *t_proj = mcode_store_add_thread(
            &s, mcode_store_find_project(&s, pid_match), "General work",
            APP_AGENT_CLAUDE, "", false, NULL, NULL);
        mcode_thread *t_body = mcode_store_add_thread(
            &s, mcode_store_find_project(&s, pid_other), "Discuss nebula integration",
            APP_AGENT_CLAUDE, "", false, NULL, NULL);
        CHECK(t_proj && t_body);
        char tid_proj[MCODE_ID_MAX], tid_body[MCODE_ID_MAX];
        snprintf(tid_proj, sizeof tid_proj, "%s", t_proj ? t_proj->id : "");
        snprintf(tid_body, sizeof tid_body, "%s", t_body ? t_body->id : "");
        CHECK(mcode_store_save(&s, db_path));
        int pn = mcode_store_search_threads(&s, "nebula", hits, 32);
        CHECK(pn >= 2);
        if (pn >= 2) {
            CHECK(strcmp(hits[0], tid_proj) == 0);
            CHECK(strcmp(hits[1], tid_body) == 0);
        }
    }
    mcode_store_free(&s);
}

static void test_files_crud_and_search(void) {
    char dir[MCODE_PATH_MAX];
    make_temp_dir(dir, sizeof dir, "files");
    char err[256] = "";

    CHECK(mcode_dir_create(dir, "sub", err, sizeof err));
    CHECK(mcode_file_create(dir, "sub/hello.c", err, sizeof err));
    const char *src = "int answer(void) {\n    return 42;\n}\n";
    CHECK(mcode_file_write(dir, "sub/hello.c", src, strlen(src), err, sizeof err));

    char *buf = NULL;
    size_t cap = 0;
    bool is_bin = false, trunc = false;
    int64_t fsz = 0;
    CHECK(mcode_file_read_preview(dir, "sub/hello.c", &buf, &cap, &is_bin, &trunc, &fsz));
    CHECK(!is_bin && !trunc && fsz == (int64_t)strlen(src));
    CHECK_STR(buf, src);
    free(buf);

    /* Early 8 KB binary probe and post-8 KB NUL detection */
    {
        size_t sz12k = 12288;
        char *payload = malloc(sz12k);
        CHECK(payload != NULL);
        if (payload) {
            memset(payload, 'A', sz12k);
            CHECK(mcode_file_write(dir, "sub/text12k.txt", payload, sz12k, err, sizeof err));
            CHECK(mcode_file_read_preview(dir, "sub/text12k.txt", &buf, &cap, &is_bin, &trunc, &fsz));
            CHECK(!is_bin && !trunc && fsz == (int64_t)sz12k && buf && strlen(buf) == sz12k);
            free(buf);

            /* NUL inside first 8 KB bails early with exact file size and truncated flag */
            payload[64] = '\0';
            CHECK(mcode_file_write(dir, "sub/bin_head.bin", payload, sz12k, err, sizeof err));
            CHECK(mcode_file_read_preview_ex(dir, "sub/bin_head.bin", 10240,
                                             &buf, &cap, &is_bin, &trunc, &fsz));
            CHECK(is_bin && trunc && fsz == (int64_t)sz12k && buf && buf[0] == '\0');
            free(buf);
            CHECK(mcode_file_read_preview(dir, "sub/bin_head.bin", NULL, NULL, &is_bin, NULL, &fsz));
            CHECK(is_bin && fsz == (int64_t)sz12k);

            /* NUL after first 8 KB is still detected as binary */
            payload[64] = 'A';
            payload[10000] = '\0';
            CHECK(mcode_file_write(dir, "sub/bin_tail.bin", payload, sz12k, err, sizeof err));
            CHECK(mcode_file_read_preview(dir, "sub/bin_tail.bin", &buf, &cap, &is_bin, &trunc, &fsz));
            CHECK(is_bin && !trunc && fsz == (int64_t)sz12k && buf && buf[0] == '\0');
            free(buf);

            /* Empty file stays non-binary */
            CHECK(mcode_file_write(dir, "sub/empty.txt", "", 0, err, sizeof err));
            CHECK(mcode_file_read_preview(dir, "sub/empty.txt", &buf, &cap, &is_bin, &trunc, &fsz));
            CHECK(!is_bin && !trunc && fsz == 0 && buf && buf[0] == '\0');
            free(buf);

            free(payload);
            CHECK(mcode_file_delete(dir, "sub/text12k.txt", err, sizeof err));
            CHECK(mcode_file_delete(dir, "sub/bin_head.bin", err, sizeof err));
            CHECK(mcode_file_delete(dir, "sub/bin_tail.bin", err, sizeof err));
            CHECK(mcode_file_delete(dir, "sub/empty.txt", err, sizeof err));
        }
    }

    /* Path traversal, root delete, and directory preview rejected */
    CHECK(!mcode_file_write(dir, "../escape.txt", "x", 1, err, sizeof err));
    CHECK(!mcode_file_delete(dir, ".", err, sizeof err));
    CHECK(!mcode_file_delete(dir, "./", err, sizeof err));
    CHECK(!mcode_file_delete(dir, "/", err, sizeof err));
    CHECK(!mcode_file_read_preview(dir, "../escape.txt", &buf, &cap, &is_bin, &trunc, &fsz));
    CHECK(!mcode_file_read_preview(dir, "sub", &buf, &cap, &is_bin, &trunc, &fsz));

#ifndef _WIN32
    /* Rewriting an executable file preserves its POSIX mode bits */
    {
        char sh_full[MCODE_PATH_MAX];
        snprintf(sh_full, sizeof sh_full, "%s/sub/run.sh", dir);
        CHECK(mcode_file_write(dir, "sub/run.sh", "#!/bin/sh\necho 1\n", 17, err, sizeof err));
        CHECK(chmod(sh_full, 0755) == 0);
        CHECK(mcode_file_write(dir, "sub/run.sh", "#!/bin/sh\necho 2\n", 17, err, sizeof err));
        struct stat st;
        CHECK(stat(sh_full, &st) == 0 && (st.st_mode & 0111) != 0);
        CHECK(mcode_file_delete(dir, "sub/run.sh", err, sizeof err));
    }
#endif

    /* Rename */
    CHECK(mcode_file_rename(dir, "sub/hello.c", "sub/world.c", err, sizeof err));

    /* List files */
    char (*paths)[512] = NULL;
    int fcount = mcode_project_list_files(dir, false, &paths, 128);
    CHECK(fcount == 1);
    if (fcount == 1) CHECK_STR(paths[0], "sub/world.c");
    free(paths);

    /* Project text search */
    mcode_search_hit hits[16];
    int nhits = mcode_project_search_text(dir, false, "return 42", false, hits, 16);
    CHECK(nhits == 1);
    if (nhits == 1) {
        CHECK_STR(hits[0].rel_path, "sub/world.c");
        CHECK(hits[0].line == 2);
    }

    /* Delete */
    CHECK(mcode_file_delete(dir, "sub", err, sizeof err));

    /* File tree multi-select, range selection, refresh preservation, and collapse cleanup */
    {
        CHECK(mcode_file_create(dir, "a.txt", err, sizeof err));
        CHECK(mcode_file_create(dir, "b.txt", err, sizeof err));
        CHECK(mcode_file_create(dir, "c.txt", err, sizeof err));
        CHECK(mcode_file_create(dir, "d.txt", err, sizeof err));
        CHECK(mcode_file_create(dir, "folder/child.txt", err, sizeof err));

        mcode_file_tree ft;
        mcode_file_tree_init(&ft);
        mcode_file_tree_refresh(&ft, dir, false, NULL, 0);
        CHECK(ft.count == 5); /* folder, a.txt, b.txt, c.txt, d.txt */

        int idx_folder = -1, idx_a = -1, idx_b = -1, idx_c = -1, idx_d = -1;
        for (int i = 0; i < ft.count; ++i) {
            if (strcmp(ft.nodes[i].rel_path, "folder") == 0) idx_folder = i;
            else if (strcmp(ft.nodes[i].rel_path, "a.txt") == 0) idx_a = i;
            else if (strcmp(ft.nodes[i].rel_path, "b.txt") == 0) idx_b = i;
            else if (strcmp(ft.nodes[i].rel_path, "c.txt") == 0) idx_c = i;
            else if (strcmp(ft.nodes[i].rel_path, "d.txt") == 0) idx_d = i;
        }
        CHECK(idx_folder >= 0 && idx_a >= 0 && idx_b >= 0 && idx_c >= 0 && idx_d >= 0);

        /* Single select + toggle select */
        mcode_file_tree_select_only(&ft, idx_a);
        CHECK(mcode_file_tree_selected_count(&ft) == 1 && ft.nodes[idx_a].selected);
        CHECK_STR(ft.anchor_path, "a.txt");

        mcode_file_tree_toggle_select(&ft, idx_c);
        CHECK(mcode_file_tree_selected_count(&ft) == 2 && ft.nodes[idx_a].selected && ft.nodes[idx_c].selected);
        mcode_file_tree_toggle_select(&ft, idx_a);
        CHECK(mcode_file_tree_selected_count(&ft) == 1 && !ft.nodes[idx_a].selected && ft.nodes[idx_c].selected);

        /* Shift range select preserves anchor */
        mcode_file_tree_select_only(&ft, idx_a);
        mcode_file_tree_select_range(&ft, idx_c, false);
        CHECK(mcode_file_tree_selected_count(&ft) == 3 &&
              ft.nodes[idx_a].selected && ft.nodes[idx_b].selected && ft.nodes[idx_c].selected &&
              !ft.nodes[idx_d].selected);
        CHECK_STR(ft.anchor_path, "a.txt");
        mcode_file_tree_select_range(&ft, idx_d, false);
        CHECK(mcode_file_tree_selected_count(&ft) == 4 && ft.nodes[idx_d].selected);

        /* Additive range select keeps prior non-contiguous selection */
        mcode_file_tree_select_only(&ft, idx_folder);
        mcode_file_tree_toggle_select(&ft, idx_b);
        mcode_file_tree_select_range(&ft, idx_d, true);
        CHECK(mcode_file_tree_selected_count(&ft) == 4 &&
              ft.nodes[idx_folder].selected && !ft.nodes[idx_a].selected &&
              ft.nodes[idx_b].selected && ft.nodes[idx_c].selected && ft.nodes[idx_d].selected);

        /* Expand folder, select child, refresh preserves selection, collapse clears hidden selection */
        CHECK(mcode_file_tree_toggle(&ft, idx_folder));
        {
            int vis[16];
            int vn = mcode_file_tree_collect_visible(&ft, vis, 16);
            CHECK(vn == 6);
            CHECK_STR(ft.nodes[vis[0]].rel_path, "folder");
            CHECK_STR(ft.nodes[vis[1]].rel_path, "folder/child.txt");
            CHECK_STR(ft.nodes[vis[2]].rel_path, "a.txt");
            CHECK_STR(ft.nodes[vis[5]].rel_path, "d.txt");
        }
        int idx_child = -1;
        for (int i = 0; i < ft.count; ++i) {
            if (strcmp(ft.nodes[i].rel_path, "folder/child.txt") == 0) idx_child = i;
        }
        CHECK(idx_child >= 0);
        mcode_file_tree_select_only(&ft, idx_child);
        mcode_file_tree_refresh(&ft, dir, false, NULL, 0);
        CHECK(mcode_file_tree_selected_count(&ft) == 1);
        CHECK_STR(ft.anchor_path, "folder/child.txt");

        idx_folder = -1;
        for (int i = 0; i < ft.count; ++i) {
            if (strcmp(ft.nodes[i].rel_path, "folder") == 0) idx_folder = i;
        }
        CHECK(idx_folder >= 0 && !mcode_file_tree_toggle(&ft, idx_folder));
        CHECK(mcode_file_tree_selected_count(&ft) == 0 && ft.anchor_path[0] == '\0');

        /* Select all visible skips collapsed hidden children */
        mcode_file_tree_select_all_visible(&ft);
        CHECK(mcode_file_tree_selected_count(&ft) == 5);
        mcode_file_tree_clear_selection(&ft);
        CHECK(mcode_file_tree_selected_count(&ft) == 0);

        mcode_file_tree_free(&ft);
        CHECK(mcode_file_delete(dir, "a.txt", err, sizeof err));
        CHECK(mcode_file_delete(dir, "b.txt", err, sizeof err));
        CHECK(mcode_file_delete(dir, "c.txt", err, sizeof err));
        CHECK(mcode_file_delete(dir, "d.txt", err, sizeof err));
        CHECK(mcode_file_delete(dir, "folder", err, sizeof err));
    }
}

static void check_file_eq(const char *root, const char *rel, const char *want) {
    char *txt = NULL;
    CHECK(mcode_file_read_preview(root, rel, &txt, NULL, NULL, NULL, NULL));
    CHECK_STR(txt, want);
    free(txt);
}

static void test_git_workflows(void) {
    char name[128] = "", pr_url[512] = "";
    mcode_git_repo_name_from_url("git@github.com:mzgs/Mcode.git", name, sizeof name);
    CHECK_STR(name, "Mcode");
    CHECK(mcode_git_build_pr_url("git@github.com:mzgs/Mcode.git", "main", "feat/wt", "Add WT", pr_url, sizeof pr_url));
    CHECK(strstr(pr_url, "https://github.com/mzgs/Mcode/compare/main...feat%2Fwt") != NULL);

    char repo[MCODE_PATH_MAX], err[256] = "";
    make_temp_dir(repo, sizeof repo, "git");
    if (!mcode_git_init_repo(repo, err, sizeof err)) return;

    int rc = 0;
    const char *cfg_name[] = { "git", "config", "user.name", "Mcode Test", NULL };
    const char *cfg_mail[] = { "git", "config", "user.email", "test@mcode.local", NULL };
    const char *cfg_crlf[] = { "git", "config", "core.autocrlf", "false", NULL };
    (void)mcode_proc_run_capture(cfg_name, repo, true, &rc, NULL, NULL);
    (void)mcode_proc_run_capture(cfg_mail, repo, true, &rc, NULL, NULL);
    (void)mcode_proc_run_capture(cfg_crlf, repo, true, &rc, NULL, NULL);

    CHECK(mcode_file_write(repo, ".gitignore", "ignored.log\n", 12, err, sizeof err));
    CHECK(mcode_file_write(repo, "a.txt", "hello\n", 6, err, sizeof err));
    CHECK(mcode_git_commit_all(repo, "initial commit", err, sizeof err));

    CHECK(mcode_git_create_branch(repo, "feat/demo", NULL, err, sizeof err));
    mcode_git_branch branches[16];
    int bcnt = mcode_git_list_branches(repo, branches, 16);
    bool found_feat = false;
    for (int i = 0; i < bcnt; ++i) {
        if (strcmp(branches[i].name, "feat/demo") == 0 && branches[i].is_current) found_feat = true;
    }
    CHECK(bcnt >= 2 && found_feat);

    /* Turn checkpoint captures tracked + non-ignored untracked files, survives git gc,
     * removes post-checkpoint agent-created files on restore, and preserves .gitignored files. */
    CHECK(mcode_file_write(repo, "ignored.log", "keep-ignored\n", 13, err, sizeof err));
    CHECK(mcode_file_write(repo, "pre_untracked.txt", "keep-pre\n", 9, err, sizeof err));
    char tree_hash[64] = "";
    CHECK(mcode_git_capture_tree(repo, tree_hash, sizeof tree_hash) && strlen(tree_hash) >= 40);
    {
        const char *gc_argv[] = { "git", "gc", "--prune=now", NULL };
        (void)mcode_proc_run_capture(gc_argv, repo, true, &rc, NULL, NULL);
        CHECK(rc == 0);
        const char *cat_argv[] = { "git", "cat-file", "-t", tree_hash, NULL };
        char *cat_out = NULL;
        CHECK(mcode_proc_run_capture(cat_argv, repo, true, &rc, &cat_out, NULL) && rc == 0 &&
              cat_out && strstr(cat_out, "tree") != NULL);
        free(cat_out);
        /* Private checkpoint ref must not pollute branches list */
        int bcnt_after = mcode_git_list_branches(repo, branches, 16);
        for (int i = 0; i < bcnt_after; ++i) {
            CHECK(strstr(branches[i].name, "mcode/checkpoints") == NULL);
        }
    }
    CHECK(mcode_file_write(repo, "a.txt", "mutated\n", 8, err, sizeof err));
    CHECK(mcode_file_delete(repo, "pre_untracked.txt", err, sizeof err));
    CHECK(mcode_file_write(repo, "agent_created.txt", "temp\n", 5, err, sizeof err));
    CHECK(mcode_file_write(repo, "agent_dir/sub.txt", "nested\n", 7, err, sizeof err));
    CHECK(mcode_git_restore_tree(repo, tree_hash, err, sizeof err));
    check_file_eq(repo, "a.txt", "hello\n");
    check_file_eq(repo, "pre_untracked.txt", "keep-pre\n");
    check_file_eq(repo, "ignored.log", "keep-ignored\n");
    {
        int64_t sz = 0, ms = 0, mns = 0;
        CHECK(!mcode_file_stat(repo, "agent_created.txt", &sz, &ms, &mns));
        CHECK(!mcode_file_stat(repo, "agent_dir/sub.txt", &sz, &ms, &mns));
        CHECK(mcode_file_stat(repo, "a.txt", &sz, &ms, &mns) && sz == 6);
    }
    CHECK(mcode_file_delete(repo, "pre_untracked.txt", err, sizeof err));
    CHECK(mcode_file_delete(repo, "ignored.log", err, sizeof err));

    CHECK(mcode_file_write(repo, "a.txt", "changed\n", 8, err, sizeof err));
    CHECK(mcode_git_discard_file(repo, "a.txt", false, err, sizeof err));
    check_file_eq(repo, "a.txt", "hello\n");

    CHECK(mcode_file_write(repo, "a.txt", "stashed\n", 8, err, sizeof err));
    CHECK(mcode_git_stash_push(repo, "wip test", false, err, sizeof err));
    mcode_git_stash_entry stashes[8];
    CHECK(mcode_git_stash_list(repo, stashes, 8) == 1);
    CHECK(mcode_git_stash_pop(repo, "stash@{0}", err, sizeof err));
    check_file_eq(repo, "a.txt", "stashed\n");
    CHECK(mcode_git_discard_file(repo, "a.txt", false, err, sizeof err));

    mcode_git_commit commits[8];
    CHECK(mcode_git_log(repo, 8, commits) >= 1);
    CHECK_STR(commits[0].subject, "initial commit");
    char *patch = NULL;
    CHECK(mcode_git_show_commit(repo, commits[0].hash, 65536, &patch));
    CHECK(patch && strstr(patch, "initial commit") != NULL);
    free(patch);

    char wt_path[MCODE_PATH_MAX] = "", wt_branch[MCODE_BRANCH_MAX] = "";
    CHECK(mcode_git_worktree_add(repo, NULL, "wt/parallel", NULL, wt_path, sizeof wt_path,
                                 wt_branch, sizeof wt_branch, err, sizeof err));
    CHECK_STR(wt_branch, "wt/parallel");
    mcode_git_worktree wts[8];
    CHECK(mcode_git_list_worktrees(repo, wts, 8) >= 2);
    CHECK(mcode_git_worktree_remove(repo, wt_path, false, err, sizeof err));

    /* Option-injection arguments rejected */
    CHECK(!mcode_git_create_branch(repo, "-bad", NULL, err, sizeof err));
    CHECK(!mcode_git_checkout_branch(repo, "--help", err, sizeof err));
    CHECK(!mcode_git_delete_branch(repo, "-D", false, err, sizeof err));
    CHECK(!mcode_git_stash_drop(repo, "--all", err, sizeof err));
    CHECK(!mcode_git_restore_tree(repo, "--patch", err, sizeof err));

    /* Non-ASCII filename roundtrip (requires core.quotepath=false) */
    {
        const char *u_name = "caf\xc3\xa9.txt";
        CHECK(mcode_file_write(repo, u_name, "espresso\n", 9, err, sizeof err));
        mcode_diff_file *df = NULL;
        int dcnt = 0, add = 0, rem = 0;
        CHECK(mcode_git_list_changes(repo, &df, &dcnt, &add, &rem));
        bool found_utf8 = false;
        for (int i = 0; i < dcnt; ++i) {
            if (strcmp(df[i].path, u_name) == 0) found_utf8 = true;
        }
        CHECK(found_utf8);
        free(df);
        CHECK(mcode_git_stage_file(repo, u_name, err, sizeof err));
        CHECK(mcode_git_unstage_file(repo, u_name, err, sizeof err));
        CHECK(mcode_git_discard_file(repo, u_name, true, err, sizeof err));
    }

    /* Read-only status queries must use --no-optional-locks so they never collide with .git/index.lock */
    {
        char lock_path[MCODE_PATH_MAX];
        snprintf(lock_path, sizeof lock_path, "%s/.git/index.lock", repo);
        FILE *lf = fopen(lock_path, "wb");
        CHECK(lf != NULL);
        if (lf) fclose(lf);

        mcode_diff_file *df = NULL;
        int dcnt = 0;
        CHECK(mcode_git_list_changes(repo, &df, &dcnt, NULL, NULL));
        free(df);

        mcode_git_sync_status st;
        CHECK(mcode_git_get_sync_status(repo, &st) && st.valid);
        CHECK(remove(lock_path) == 0);
    }
}

typedef struct {
    mcode_mutex mu;
    bool exited;
    bool killed;
} proc_kill_state;

static void on_proc_kill_exit(int exit_code, bool killed, void *user) {
    (void)exit_code;
    proc_kill_state *st = (proc_kill_state *)user;
    mcode_mutex_lock(&st->mu);
    st->exited = true;
    st->killed = killed;
    mcode_mutex_unlock(&st->mu);
}

static void test_proc_kill_and_capture(void) {
#ifndef _WIN32
    /* 1. mcode_proc_kill must still deliver on_exit(..., killed=true) */
    proc_kill_state st;
    memset(&st, 0, sizeof st);
    mcode_mutex_init(&st.mu);
    const char *sleep_argv[] = { "sleep", "30", NULL };
    mcode_proc *p = mcode_proc_spawn(&(mcode_proc_desc){
        .argv = sleep_argv,
        .merge_stderr = true,
        .on_exit = on_proc_kill_exit,
        .user = &st,
    });
    CHECK(p != NULL);
    if (p) {
        mcode_proc_kill(p);
        mcode_proc_destroy(p);
        CHECK(st.exited && st.killed);
    }
    mcode_mutex_destroy(&st.mu);

    /* 2. merge_stderr=false must exclude stderr from captured stdout */
    const char *split_argv[] = { "sh", "-c", "printf out_only; printf err_only >&2", NULL };
    int rc = -1;
    char *out = NULL;
    size_t out_len = 0;
    CHECK(mcode_proc_run_capture(split_argv, NULL, false, &rc, &out, &out_len));
    CHECK(rc == 0 && out != NULL);
    if (out) {
        CHECK_STR(out, "out_only");
        CHECK(strstr(out, "err_only") == NULL);
        free(out);
    }

    /* 3. mcode_proc_run_capture_limit caps output bytes */
    const char *cap_argv[] = { "sh", "-c", "printf 0123456789", NULL };
    out = NULL;
    out_len = 0;
    CHECK(mcode_proc_run_capture_limit(cap_argv, NULL, true, 5, &rc, &out, &out_len));
    CHECK(rc == 0 && out_len == 5 && out != NULL);
    if (out) {
        CHECK_STR(out, "01234");
        free(out);
    }

    /* 4. mcode_proc_run_capture_stdin waits for natural exit (does not prematurely SIGTERM) */
    const char *stdin_argv[] = { "sh", "-c", "sleep 0.05; cat", NULL };
    const char stdin_payload[] = "hello-stdin-42\n";
    bool timed_out = true;
    out = NULL;
    out_len = 0;
    CHECK(mcode_proc_run_capture_stdin(stdin_argv, NULL, stdin_payload, sizeof(stdin_payload) - 1,
                                       true, 5000, &rc, &timed_out, &out, &out_len));
    CHECK(!timed_out && rc == 0 && out != NULL);
    if (out) {
        CHECK_STR(out, "hello-stdin-42\n");
        free(out);
    }

    /* 5. mcode_proc_run_capture_stdin captures non-zero stderr without timing out */
    const char *fail_argv[] = { "sh", "-c", "cat >/dev/null; printf 'bad-input\\n' >&2; exit 7", NULL };
    timed_out = true;
    out = NULL;
    out_len = 0;
    CHECK(mcode_proc_run_capture_stdin(fail_argv, NULL, "abc", 3,
                                       true, 5000, &rc, &timed_out, &out, &out_len));
    CHECK(!timed_out && rc == 7 && out != NULL);
    if (out) {
        CHECK(strstr(out, "bad-input") != NULL);
        free(out);
    }

    /* 6. mcode_proc_run_capture_stdin enforces timeout and kills stalled child */
    const char *hang_argv[] = { "sleep", "10", NULL };
    timed_out = false;
    out = NULL;
    CHECK(!mcode_proc_run_capture_stdin(hang_argv, NULL, "", 0,
                                        true, 120, &rc, &timed_out, &out, NULL));
    CHECK(timed_out && rc == -1);
    free(out);

#ifdef __APPLE__
    /* 7. Interactive /usr/bin/security -i runs to EOF and exits 0 (read-only command, no keychain access) */
    const char *sec_argv[] = { "/usr/bin/security", "-i", NULL };
    const char sec_cmd[] = "help\n";
    timed_out = true;
    out = NULL;
    out_len = 0;
    CHECK(mcode_proc_run_capture_stdin(sec_argv, NULL, sec_cmd, sizeof(sec_cmd) - 1,
                                       true, 5000, &rc, &timed_out, &out, &out_len));
    CHECK(!timed_out && rc == 0 && out != NULL);
    if (out) {
        CHECK(strstr(out, "add-generic-password") != NULL);
        free(out);
    }
#endif
#endif
}

static void test_image_cache_eviction(void) {
    char dir[MCODE_PATH_MAX], path[MCODE_PATH_MAX], block[1024];
    make_temp_dir(dir, sizeof dir, "imgcache");
    memset(block, 'X', sizeof block);
    static const char *const k_names[] = { "a.png", "b.png", "c.png" };
    for (int i = 0; i < 3; ++i) {
        snprintf(path, sizeof path, "%s/%s", dir, k_names[i]);
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(block, 1, sizeof block, f); fclose(f); }
    }
    CHECK(mcode_images_prune_dir(dir, 1500, 0) >= 2);
}

static void test_image_attachments_and_store(void) {
    CHECK(MCODE_COMPOSER_MAX == 131072);
    CHECK(MCODE_MAX_PROMPT_IMAGES == 20);

    /* 0. Dynamic composer_draft supports up to 128 KiB (UTF-8-safe clamp) */
    {
        mcode_thread dt;
        memset(&dt, 0, sizeof dt);
        size_t big_n = 100u * 1024u;
        char *big = malloc(big_n + 1);
        CHECK(big != NULL);
        if (big) {
            memset(big, 'a', big_n);
            memcpy(big + big_n - 8, "END_100K", 8);
            big[big_n] = '\0';
            CHECK(mcode_thread_set_composer_draft(&dt, big));
            CHECK(dt.composer_draft.len == big_n);
            CHECK(strcmp(mcode_str_cstr(&dt.composer_draft) + big_n - 8, "END_100K") == 0);
            free(big);
        }
        /* Place a 3-byte UTF-8 euro sign starting at byte MCODE_COMPOSER_MAX - 2 so it straddles the cap */
        size_t over_n = (size_t)MCODE_COMPOSER_MAX + 64;
        char *over = malloc(over_n + 1);
        CHECK(over != NULL);
        if (over) {
            memset(over, 'b', over_n);
            size_t boundary = (size_t)MCODE_COMPOSER_MAX - 2;
            over[boundary]     = (char)0xE2;
            over[boundary + 1] = (char)0x82;
            over[boundary + 2] = (char)0xAC;
            over[over_n] = '\0';
            CHECK(mcode_thread_set_composer_draft(&dt, over));
            CHECK(dt.composer_draft.len == boundary);
            CHECK(mcode_utf8_is_valid(mcode_str_cstr(&dt.composer_draft), dt.composer_draft.len));
            free(over);
        }
        mcode_thread_free(&dt);
    }

    /* 1. mcode_image_list add / dedup / cap / remove / copy */
    mcode_image_list list;
    mcode_image_list_init(&list);
    CHECK(mcode_image_list_add(&list, "/Users/test/Desktop/img1.jpg"));
    CHECK(mcode_image_list_add(&list, "/Users/test/Desktop/img1.jpg")); /* dedup */
    CHECK(list.count == 1);
    for (int i = 2; i <= MCODE_MAX_PROMPT_IMAGES; ++i) {
        char p[128];
        snprintf(p, sizeof p, "/Users/test/Desktop/img%d.png", i);
        CHECK(mcode_image_list_add(&list, p));
    }
    CHECK(list.count == MCODE_MAX_PROMPT_IMAGES);
    CHECK(!mcode_image_list_add(&list, "/Users/test/Desktop/overflow.png"));
    CHECK(mcode_image_list_remove(&list, 0));
    CHECK(list.count == MCODE_MAX_PROMPT_IMAGES - 1);
    CHECK_STR(list.items[0], "/Users/test/Desktop/img2.png");

    mcode_image_list copy;
    mcode_image_list_init(&copy);
    CHECK(mcode_image_list_copy(&copy, &list));
    CHECK(copy.count == list.count);
    CHECK_STR(copy.items[0], list.items[0]);
    mcode_image_list_free(&copy);
    mcode_image_list_free(&list);

    /* 2. Store persistence + fork + export for turn prompt_images, steer images & queued images */
    char dir[MCODE_PATH_MAX], state_path[MCODE_PATH_MAX];
    make_temp_dir(dir, sizeof dir, "imgstore");
    snprintf(state_path, sizeof state_path, "%s/mcode.db", dir);

    mcode_store s;
    mcode_store_init(&s);
    mcode_project *p = mcode_store_add_project(&s, dir, "imgstore");
    CHECK(p != NULL);
    mcode_thread *t = mcode_store_add_thread(&s, p, "Image thread", APP_AGENT_CLAUDE,
                                             "", false, dir, "main");
    CHECK(t != NULL);
    mcode_turn *tr = mcode_thread_add_turn(t, "explain");
    CHECK(tr != NULL);
    CHECK(mcode_image_list_add(&tr->prompt_images, "/Users/test/Desktop/image.jpg"));
    mcode_block *sb = mcode_turn_add_block(tr, MCODE_BLOCK_STEER);
    CHECK(sb != NULL);
    mcode_str_set(&sb->text, "also check bottom right");
    CHECK(mcode_image_list_add(&sb->images, "/Users/test/Desktop/detail.png"));

    const char *qimgs[] = { "/Users/test/Desktop/queued.webp" };
    CHECK(mcode_thread_queue_push_ex(t, "", qimgs, 1) != NULL); /* image-only queued msg */
    CHECK(mcode_store_save(&s, state_path));

    mcode_thread *forked = mcode_store_fork_thread(&s, t, -1, "Forked Image Thread");
    CHECK(forked != NULL && forked->turn_count == 1);
    CHECK(forked->turns[0].prompt_images.count == 1);
    CHECK_STR(forked->turns[0].prompt_images.items[0], "/Users/test/Desktop/image.jpg");
    CHECK(forked->turns[0].block_count == 1 && forked->turns[0].blocks[0].images.count == 1);
    CHECK_STR(forked->turns[0].blocks[0].images.items[0], "/Users/test/Desktop/detail.png");

    char *md = mcode_store_export_thread_markdown(forked, p);
    CHECK(md != NULL && strstr(md, "![image.jpg](/Users/test/Desktop/image.jpg)") != NULL &&
          strstr(md, "explain") != NULL);
    free(md);

    mcode_store loaded;
    mcode_store_init(&loaded);
    CHECK(mcode_store_load(&loaded, state_path));
    CHECK(loaded.thread_count == 1 && loaded.threads[0].turn_count == 1);
    CHECK_STR(mcode_str_cstr(&loaded.threads[0].turns[0].prompt), "explain");
    CHECK(loaded.threads[0].turns[0].prompt_images.count == 1);
    CHECK_STR(loaded.threads[0].turns[0].prompt_images.items[0], "/Users/test/Desktop/image.jpg");
    CHECK(loaded.threads[0].turns[0].block_count == 1 &&
          loaded.threads[0].turns[0].blocks[0].images.count == 1);
    CHECK_STR(loaded.threads[0].turns[0].blocks[0].images.items[0], "/Users/test/Desktop/detail.png");
    CHECK(loaded.threads[0].queued_count == 1 &&
          loaded.threads[0].queued_msgs[0].images.count == 1);
    CHECK_STR(loaded.threads[0].queued_msgs[0].images.items[0], "/Users/test/Desktop/queued.webp");

    mcode_store_free(&loaded);
    mcode_store_free(&s);
}

static void test_prior_context_after_fork_and_rewind(void) {
    mcode_store s;
    mcode_store_init(&s);
    mcode_project *p = mcode_store_add_project(&s, "/tmp/prior-ctx-proj", "prior-ctx");
    CHECK(p != NULL);
    mcode_thread *t = mcode_store_add_thread(&s, p, "Auth refactor", APP_AGENT_CLAUDE,
                                             "sonnet", false, "/tmp/prior-ctx-proj", "main");
    CHECK(t != NULL);
    snprintf(t->session_id, sizeof t->session_id, "sess_original_123");

    mcode_turn *t1 = mcode_thread_add_turn(t, "Inspect auth.c for token bugs");
    CHECK(t1 != NULL);
    mcode_block *b1_tool = mcode_turn_add_block(t1, MCODE_BLOCK_TOOL);
    snprintf(b1_tool->tool_name, sizeof b1_tool->tool_name, "Read");
    snprintf(b1_tool->tool_detail, sizeof b1_tool->tool_detail, "src/auth.c");
    mcode_block *b1_txt = mcode_turn_add_block(t1, MCODE_BLOCK_TEXT);
    mcode_str_set(&b1_txt->text, "Found an expiry check bug in verify_token().");

    mcode_turn *t2 = mcode_thread_add_turn(t, "Fix verify_token and add a test");
    CHECK(t2 != NULL);
    mcode_block *b2_steer = mcode_turn_add_block(t2, MCODE_BLOCK_STEER);
    mcode_str_set(&b2_steer->text, "Also reject clock skew > 60s");
    mcode_block *b2_txt = mcode_turn_add_block(t2, MCODE_BLOCK_TEXT);
    mcode_str_set(&b2_txt->text, "Updated verify_token() and added unit tests.");

    /* Full Claude fork preserves session_id with pending native --fork-session. */
    mcode_thread *forked = mcode_store_fork_thread(&s, t, -1, "Auth refactor (Fork)");
    CHECK(forked != NULL && forked->turn_count == 2);
    CHECK_STR(forked->session_id, "sess_original_123");
    CHECK(forked->session_fork_pending);
    CHECK_STR(forked->fork_last_turn_id, "");

    /* Partial Claude fork clears session_id and replays bounded prior context. */
    mcode_thread *partial = mcode_store_fork_thread(&s, t, 1, "Auth refactor (Partial)");
    CHECK(partial != NULL && partial->session_id[0] == '\0' &&
          !partial->session_fork_pending && partial->turn_count == 1);

    /* Prior context formatter preserves full transcript when replaying into a fresh session. */
    mcode_str ctx;
    mcode_str_init(&ctx);
    CHECK(mcode_agent_format_prior_context(forked, 24576, &ctx));
    const char *cs = mcode_str_cstr(&ctx);
    CHECK(strstr(cs, "[Prior Conversation Context]") != NULL);
    CHECK(strstr(cs, "Inspect auth.c for token bugs") != NULL);
    CHECK(strstr(cs, "[Tool: Read src/auth.c]") != NULL);
    CHECK(strstr(cs, "Found an expiry check bug") != NULL);
    CHECK(strstr(cs, "Also reject clock skew > 60s") != NULL);
    CHECK(strstr(cs, "Updated verify_token()") != NULL);

    /* Tight budget keeps newest turns and notes omitted earlier turns. */
    CHECK(mcode_agent_format_prior_context(forked, 420, &ctx));
    cs = mcode_str_cstr(&ctx);
    CHECK(strstr(cs, "[Earlier turns omitted]") != NULL);
    CHECK(strstr(cs, "Updated verify_token()") != NULL);
    CHECK(strstr(cs, "Inspect auth.c for token bugs") == NULL);

    /* Rewind (truncate) on Claude clears session_id + fork_pending and keeps only remaining turns. */
    CHECK(mcode_store_truncate_turns(forked, 1));
    CHECK(forked->session_id[0] == '\0' && !forked->session_fork_pending && forked->turn_count == 1);
    CHECK(mcode_agent_format_prior_context(forked, 24576, &ctx));
    cs = mcode_str_cstr(&ctx);
    CHECK(strstr(cs, "Inspect auth.c for token bugs") != NULL);
    CHECK(strstr(cs, "Updated verify_token()") == NULL);

    /* Empty thread produces no prior context. */
    CHECK(mcode_store_truncate_turns(forked, 0));
    CHECK(!mcode_agent_format_prior_context(forked, 24576, &ctx));

    mcode_str_free(&ctx);
    mcode_store_free(&s);
}

static void test_default_projects_dir(void) {
    char fake_home[MCODE_PATH_MAX], dev_dir[MCODE_PATH_MAX], expected[MCODE_PATH_MAX];
    make_temp_dir(fake_home, sizeof fake_home, "projhome");
#ifdef _WIN32
    for (char *p = fake_home; *p; ++p) if (*p == '/') *p = '\\';
    snprintf(dev_dir, sizeof dev_dir, "%s\\Developer", fake_home);
    (void)_mkdir(dev_dir);
    snprintf(expected, sizeof expected, "%s\\.mcode\\projects", fake_home);

    char saved_home[MCODE_PATH_MAX] = "";
    DWORD slen = GetEnvironmentVariableA("USERPROFILE", saved_home, sizeof saved_home);
    bool had_home = (slen > 0 && slen < sizeof saved_home);
    CHECK(SetEnvironmentVariableA("USERPROFILE", fake_home) != 0);
#else
    snprintf(dev_dir, sizeof dev_dir, "%s/Developer", fake_home);
    (void)mkdir(dev_dir, 0755);
    snprintf(expected, sizeof expected, "%s/.mcode/projects", fake_home);

    const char *orig_home = getenv("HOME");
    char saved_home[MCODE_PATH_MAX] = "";
    bool had_home = (orig_home != NULL);
    if (had_home) snprintf(saved_home, sizeof saved_home, "%s", orig_home);
    CHECK(setenv("HOME", fake_home, 1) == 0);
#endif

    char got[MCODE_PATH_MAX] = "";
    mcode_git_default_projects_dir(got, sizeof got);
    CHECK_STR(got, expected);

    char created[MCODE_PATH_MAX] = "", err[256] = "";
    CHECK(mcode_git_create_project_dir(got, "starter", false, created, sizeof created, err, sizeof err));
    CHECK(strstr(created, ".mcode") != NULL && strstr(created, "projects") != NULL &&
          strstr(created, "starter") != NULL);
    struct stat st;
#ifdef _WIN32
    CHECK(stat(created, &st) == 0 && (st.st_mode & _S_IFMT) == _S_IFDIR);
#else
    CHECK(stat(created, &st) == 0 && S_ISDIR(st.st_mode));
#endif

#ifdef _WIN32
    SetEnvironmentVariableA("USERPROFILE", had_home ? saved_home : NULL);
#else
    if (had_home) setenv("HOME", saved_home, 1); else unsetenv("HOME");
#endif
}

static bool wait_git_op_result(mcode_git_op *op, bool *ok_out, char *msg_out, size_t msg_cap) {
    if (!op) return false;
    for (int i = 0; i < 400; ++i) {
        if (mcode_git_op_poll(op, ok_out, msg_out, msg_cap)) {
            mcode_git_op_destroy(op);
            return true;
        }
#ifdef _WIN32
        Sleep(15);
#else
        usleep(15000);
#endif
    }
    mcode_git_op_destroy(op);
    return false;
}

static bool run_git_cmd(const char *cwd, const char *const *argv) {
    int rc = -1;
    char *out = NULL;
    bool ok = mcode_proc_run_capture(argv, cwd, true, &rc, &out, NULL) && rc == 0;
    free(out);
    return ok;
}

static void test_git_sync_op_messages(void) {
    char bare[MCODE_PATH_MAX], local[MCODE_PATH_MAX], peer[MCODE_PATH_MAX], err[256] = "";
    make_temp_dir(bare, sizeof bare, "sync-bare");
    make_temp_dir(local, sizeof local, "sync-local");
    make_temp_dir(peer, sizeof peer, "sync-peer");

    const char *init_bare[] = { "git", "init", "--bare", NULL };
    CHECK(run_git_cmd(bare, init_bare));
    CHECK(mcode_git_init_repo(local, err, sizeof err));

    const char *set_branch[] = { "git", "checkout", "-B", "main", NULL };
    const char *cfg_name[] = { "git", "config", "user.name", "Mcode Test", NULL };
    const char *cfg_mail[] = { "git", "config", "user.email", "test@mcode.local", NULL };
    const char *cfg_rebase[] = { "git", "config", "pull.rebase", "false", NULL };
    const char *add_origin[] = { "git", "remote", "add", "origin", bare, NULL };
    CHECK(run_git_cmd(local, set_branch));
    CHECK(run_git_cmd(local, cfg_name));
    CHECK(run_git_cmd(local, cfg_mail));
    CHECK(run_git_cmd(local, cfg_rebase));
    CHECK(run_git_cmd(local, add_origin));

    CHECK(mcode_file_write(local, "README.md", "v1\n", 3, err, sizeof err));
    CHECK(mcode_git_commit_all(local, "initial", err, sizeof err));

    bool ok = false;
    char msg[256] = "";

    /* 1. Publish branch */
    CHECK(wait_git_op_result(mcode_git_op_start(MCODE_GIT_OP_PUBLISH, local, "origin", false),
                             &ok, msg, sizeof msg));
    CHECK(ok);
    CHECK_STR(msg, "Published branch main to origin.");

    /* 2. Sync when already up to date */
    CHECK(wait_git_op_result(mcode_git_op_start(MCODE_GIT_OP_SYNC, local, "origin", true),
                             &ok, msg, sizeof msg));
    CHECK(ok);
    CHECK_STR(msg, "Already up to date.");

    /* 3. Sync when 1 commit ahead -> reports pushed commit */
    CHECK(mcode_file_write(local, "a.txt", "one\n", 4, err, sizeof err));
    CHECK(mcode_git_commit_all(local, "local commit 1", err, sizeof err));
    CHECK(wait_git_op_result(mcode_git_op_start(MCODE_GIT_OP_SYNC, local, "origin", true),
                             &ok, msg, sizeof msg));
    CHECK(ok);
    CHECK_STR(msg, "Pushed 1 commit to origin/main.");

    /* Clone peer to simulate remote updates */
    const char *clone_peer[] = { "git", "clone", bare, peer, NULL };
    CHECK(run_git_cmd(bare, clone_peer));
    CHECK(run_git_cmd(peer, cfg_name));
    CHECK(run_git_cmd(peer, cfg_mail));
    const char *peer_co[] = { "git", "checkout", "main", NULL };
    CHECK(run_git_cmd(peer, peer_co));

    /* 4. Remote gets 2 commits -> Sync pulls and reports updated count */
    CHECK(mcode_file_write(peer, "r1.txt", "remote 1\n", 9, err, sizeof err));
    CHECK(mcode_git_commit_all(peer, "remote 1", err, sizeof err));
    CHECK(mcode_file_write(peer, "r2.txt", "remote 2\n", 9, err, sizeof err));
    CHECK(mcode_git_commit_all(peer, "remote 2", err, sizeof err));
    const char *peer_push[] = { "git", "push", "origin", "main", NULL };
    CHECK(run_git_cmd(peer, peer_push));

    CHECK(wait_git_op_result(mcode_git_op_start(MCODE_GIT_OP_SYNC, local, "origin", true),
                             &ok, msg, sizeof msg));
    CHECK(ok);
    CHECK_STR(msg, "Updated: pulled 2 commits from origin/main.");

    /* 5. Diverged (1 remote commit + 1 local commit) -> Sync reports pulled and pushed */
    CHECK(mcode_file_write(peer, "r3.txt", "remote 3\n", 9, err, sizeof err));
    CHECK(mcode_git_commit_all(peer, "remote 3", err, sizeof err));
    CHECK(run_git_cmd(peer, peer_push));

    CHECK(mcode_file_write(local, "l2.txt", "local 2\n", 8, err, sizeof err));
    CHECK(mcode_git_commit_all(local, "local 2", err, sizeof err));

    CHECK(wait_git_op_result(mcode_git_op_start(MCODE_GIT_OP_SYNC, local, "origin", true),
                             &ok, msg, sizeof msg));
    CHECK(ok);
    CHECK_STR(msg, "Synced: pulled 1 commit and pushed 2 commits.");

    /* 6. Fetch + Pull + Push specific messages */
    const char *peer_pull[] = { "git", "pull", "--no-edit", NULL };
    CHECK(run_git_cmd(peer, peer_pull));
    CHECK(mcode_file_write(peer, "r4.txt", "remote 4\n", 9, err, sizeof err));
    CHECK(mcode_git_commit_all(peer, "remote 4", err, sizeof err));
    CHECK(run_git_cmd(peer, peer_push));

    CHECK(wait_git_op_result(mcode_git_op_start(MCODE_GIT_OP_FETCH, local, "origin", true),
                             &ok, msg, sizeof msg));
    CHECK(ok);
    CHECK_STR(msg, "Fetched: 1 commit to pull from origin/main.");

    CHECK(wait_git_op_result(mcode_git_op_start(MCODE_GIT_OP_PULL, local, "origin", true),
                             &ok, msg, sizeof msg));
    CHECK(ok);
    CHECK_STR(msg, "Updated: pulled 1 commit from origin/main.");

    CHECK(wait_git_op_result(mcode_git_op_start(MCODE_GIT_OP_PULL, local, "origin", true),
                             &ok, msg, sizeof msg));
    CHECK(ok);
    CHECK_STR(msg, "Already up to date.");

    CHECK(wait_git_op_result(mcode_git_op_start(MCODE_GIT_OP_FETCH, local, "origin", true),
                             &ok, msg, sizeof msg));
    CHECK(ok);
    CHECK_STR(msg, "Fetched: already up to date.");

    CHECK(wait_git_op_result(mcode_git_op_start(MCODE_GIT_OP_PUSH, local, "origin", true),
                             &ok, msg, sizeof msg));
    CHECK(ok);
    CHECK_STR(msg, "Already up to date.");

    CHECK(mcode_file_write(local, "l3.txt", "local 3\n", 8, err, sizeof err));
    CHECK(mcode_git_commit_all(local, "local 3", err, sizeof err));
    CHECK(mcode_file_write(local, "l4.txt", "local 4\n", 8, err, sizeof err));
    CHECK(mcode_git_commit_all(local, "local 4", err, sizeof err));
    CHECK(wait_git_op_result(mcode_git_op_start(MCODE_GIT_OP_PUSH, local, "origin", true),
                             &ok, msg, sizeof msg));
    CHECK(ok);
    CHECK_STR(msg, "Pushed 2 commits to origin/main.");

    /* 7. Broken remote -> failure reports error */
    const char *break_rem[] = { "git", "remote", "set-url", "origin", "/nonexistent/mcode-missing-remote", NULL };
    CHECK(run_git_cmd(local, break_rem));
    CHECK(wait_git_op_result(mcode_git_op_start(MCODE_GIT_OP_SYNC, local, "origin", true),
                             &ok, msg, sizeof msg));
    CHECK(!ok && msg[0] != '\0');

    /* 8. Async local commit op (all + staged-only + invalid args) */
    CHECK(mcode_git_op_start(MCODE_GIT_OP_COMMIT, local, "origin", true) == NULL);
    CHECK(mcode_git_op_start_commit(local, "", false) == NULL);
    CHECK(mcode_file_write(local, "l5.txt", "async all\n", 10, err, sizeof err));
    {
        mcode_git_op *cop = mcode_git_op_start_commit(local, "async commit all", false);
        CHECK(cop != NULL);
        CHECK(mcode_git_op_kind_of(cop) == MCODE_GIT_OP_COMMIT);
        CHECK(wait_git_op_result(cop, &ok, msg, sizeof msg));
        CHECK(ok);
        CHECK_STR(msg, "Changes committed.");
    }
    CHECK(mcode_file_write(local, "l6.txt", "async staged\n", 13, err, sizeof err));
    CHECK(mcode_file_write(local, "l7.txt", "left unstaged\n", 14, err, sizeof err));
    CHECK(mcode_git_stage_file(local, "l6.txt", err, sizeof err));
    {
        mcode_git_op *cop = mcode_git_op_start_commit(local, "async commit staged", true);
        CHECK(cop != NULL);
        CHECK(wait_git_op_result(cop, &ok, msg, sizeof msg));
        CHECK(ok);
        CHECK_STR(msg, "Changes committed.");
    }
    {
        mcode_diff_file *rem_files = NULL;
        int rem_cnt = 0;
        CHECK(mcode_git_list_changes(local, &rem_files, &rem_cnt, NULL, NULL));
        CHECK(rem_cnt == 1 && rem_files && strcmp(rem_files[0].path, "l7.txt") == 0);
        free(rem_files);
    }
}

static void write_exec_script(const char *path, const char *body) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite(body, 1, strlen(body), f);
    fclose(f);
#ifndef _WIN32
    (void)chmod(path, 0755);
#endif
}

static void test_provider_commands(void) {
    /* 1. Pure JSON parsers for Claude, Codex, and Antigravity */
    mcode_provider_cmd out[16];

    const char *claude_json =
        "{\"type\":\"control_response\",\"response\":{\"subtype\":\"success\","
        "\"request_id\":\"mcode_cmds\",\"response\":{\"commands\":["
        "{\"name\":\"code-review\",\"description\":\"Review the current diff\\nwith checks\",\"argumentHint\":\"[focus]\",\"builtin\":true},"
        "{\"name\":\"__remote-workflow\",\"description\":\"Internal server only\",\"argumentHint\":\"\"},"
        "{\"name\":\"/compact\",\"description\":\"  Free up context  \",\"argumentHint\":\"<instructions>\"},"
        "{\"name\":\"compact\",\"description\":\"Duplicate ignored\",\"argumentHint\":\"\"}"
        "]}}}";
    int n_cl = mcode_agent_parse_claude_commands_json(claude_json, strlen(claude_json), out, 16);
    CHECK(n_cl == 2);
    if (n_cl == 2) {
        CHECK_STR(out[0].cmd, "/code-review");
        CHECK_STR(out[0].desc, "Review the current diff with checks");
        CHECK_STR(out[0].arg_hint, "[focus]");
        CHECK_STR(out[1].cmd, "/compact");
        CHECK_STR(out[1].desc, "Free up context");
        CHECK_STR(out[1].arg_hint, "<instructions>");
    }

    const char *codex_json =
        "{\"id\":2,\"result\":{\"data\":[{\"cwd\":\"/tmp/repo\",\"skills\":["
        "{\"name\":\"animate\",\"description\":\"Full desc\",\"shortDescription\":null,"
        "\"interface\":{\"shortDescription\":\"Build smooth animations\"},"
        "\"path\":\"/tmp/skills/animate/SKILL.md\",\"scope\":\"user\",\"enabled\":true},"
        "{\"name\":\"disabled-skill\",\"description\":\"Skip me\",\"path\":\"/tmp/x\",\"enabled\":false},"
        "{\"name\":\"rust-review\",\"description\":\"Audit Rust idioms\\nand safety\",\"path\":\"/tmp/skills/rust/SKILL.md\",\"enabled\":true}"
        "]}]}}";
    int n_cx = mcode_agent_parse_codex_skills_json(codex_json, strlen(codex_json), out, 16);
    CHECK(n_cx == 2);
    if (n_cx == 2) {
        CHECK_STR(out[0].cmd, "/animate");
        CHECK_STR(out[0].desc, "Build smooth animations");
        CHECK_STR(out[0].skill_path, "/tmp/skills/animate/SKILL.md");
        CHECK_STR(out[1].cmd, "/rust-review");
        CHECK_STR(out[1].desc, "Audit Rust idioms and safety");
        CHECK_STR(out[1].skill_path, "/tmp/skills/rust/SKILL.md");
    }

    char long_skill[512];
    snprintf(long_skill, sizeof long_skill,
             "[{\"name\":\"demo\",\"description\":\"%0*d🎨more\"}]", MCODE_CMD_DESC_MAX - 5, 1);
    CHECK(mcode_agent_parse_codex_skills_json(long_skill, strlen(long_skill), out, 16) == 1);
    CHECK_STR(out[0].desc + MCODE_CMD_DESC_MAX - 5, "…");

    char home[MCODE_PATH_MAX], project[MCODE_PATH_MAX];
    make_temp_dir(home, sizeof home, "skills-home");
    make_temp_dir(project, sizeof project, "skills-project");
    const char *local = "---\r\ndescription: >-\r\n  Review the\r\n  project changes\r\nname: 'review'\r\n---\r\nBody";
    const char *shared = "---\nname: review\ndescription: \"Home version\"\n---\n";
    CHECK(mcode_file_write(home, ".agents/skills/common/SKILL.md", shared, strlen(shared), NULL, 0));
    CHECK(mcode_file_write(project, ".gemini/skills/gem/SKILL.md", local, strlen(local), NULL, 0));
    CHECK(mcode_file_write(project, ".claude/skills/check/SKILL.md", "Body", 4, NULL, 0));
    CHECK(mcode_file_write(project, ".claude/skills/ignore/README.md", "Body", 4, NULL, 0));
    CHECK(mcode_agent_list_local_skills(MCODE_SKILLS_CLAUDE, project, home, out, 16) == 1);
    CHECK_STR(out[0].cmd, "/check");
    CHECK(mcode_agent_list_local_skills(MCODE_SKILLS_GEMINI, project, home, out, 16) == 1);
    CHECK_STR(out[0].cmd, "/review");
    CHECK_STR(out[0].desc, "Review the project changes");
    CHECK(strstr(out[0].skill_path, ".gemini/skills/gem/SKILL.md") != NULL);
    CHECK(mcode_agent_list_local_skills(MCODE_SKILLS_CODEX, project, home, out, 16) == 0);
    CHECK(mcode_agent_list_local_skills(MCODE_SKILLS_SHARED, project, home, out, 16) == 1);
    CHECK_STR(out[0].desc, "Home version");

    char skill_path[MCODE_PATH_MAX], delete_err[256];
    CHECK(mcode_agent_is_local_skill(MCODE_SKILLS_SHARED, home, out[0].skill_path));
    CHECK(!mcode_agent_is_local_skill(MCODE_SKILLS_CODEX, home, out[0].skill_path));
    CHECK(!mcode_agent_is_local_skill(MCODE_SKILLS_CLAUDE, home, out[0].skill_path));
    CHECK(!mcode_agent_is_local_skill(MCODE_SKILLS_SHARED, project, out[0].skill_path));
    const char *blocked[] = { ".codex/skills/.system/tool", ".codex/skills/..",
                              ".codex/skills/group/tool", ".codex/plugins/tool" };
    for (int i = 0; i < 4; ++i) {
        snprintf(skill_path, sizeof skill_path, "%s/%s/SKILL.md", project, blocked[i]);
        CHECK(!mcode_agent_is_local_skill(MCODE_SKILLS_CODEX, project, skill_path));
    }
    snprintf(skill_path, sizeof skill_path, "%s/.claude/skills/ignore/SKILL.md", project);
    CHECK(!mcode_agent_delete_skill(MCODE_SKILLS_CLAUDE, project, skill_path, delete_err, sizeof delete_err));
    CHECK(mcode_file_stat(project, ".claude/skills/ignore/README.md", NULL, NULL, NULL));
#ifndef _WIN32
    snprintf(skill_path, sizeof skill_path, "%s/.codex", project);
    CHECK(symlink(".claude", skill_path) == 0);
    snprintf(skill_path, sizeof skill_path, "%s/.codex/skills/check/SKILL.md", project);
    CHECK(!mcode_agent_delete_skill(MCODE_SKILLS_CODEX, project, skill_path, delete_err, sizeof delete_err));
    CHECK(mcode_file_stat(project, ".claude/skills/check/SKILL.md", NULL, NULL, NULL));
#endif

    int n_cx_bi = mcode_agent_codex_builtin_commands(NULL, 0);
    CHECK(n_cx_bi == 8);
    mcode_provider_cmd cx_bi[16];
    CHECK(mcode_agent_codex_builtin_commands(cx_bi, 16) == n_cx_bi);
    CHECK_STR(cx_bi[0].cmd, "/review");
    CHECK(cx_bi[0].skill_path[0] == '\0');
    CHECK(mcode_agent_is_codex_rpc_command("/review"));
    CHECK(mcode_agent_is_codex_rpc_command("/review base main"));
    CHECK(mcode_agent_is_codex_rpc_command("/compact"));
    CHECK(mcode_agent_is_codex_rpc_command("/goal ship v2"));
    CHECK(mcode_agent_is_codex_rpc_command("/shell ls"));
    CHECK(mcode_agent_is_codex_rpc_command("/mcp"));
    CHECK(!mcode_agent_is_codex_rpc_command("/plan build auth"));
    CHECK(!mcode_agent_is_codex_rpc_command("/animate"));

    const char *agy_json =
        "{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s1\","
        "\"update\":{\"sessionUpdate\":\"available_commands_update\",\"availableCommands\":["
        "{\"name\":\"goal\",\"description\":\"Run until complete\",\"input\":{\"hint\":\"<goal>\"}},"
        "{\"name\":\"compact\",\"description\":\"Compact conversation\"},"
        "{\"name\":\"plan\",\"description\":\"Plan carefully\"}"
        "]}}}";
    int n_ag = mcode_agent_parse_agy_commands_json(agy_json, strlen(agy_json), out, 16);
    CHECK(n_ag == 3);
    if (n_ag == 3) {
        CHECK_STR(out[0].cmd, "/goal");
        CHECK_STR(out[0].desc, "Run until complete");
        CHECK_STR(out[0].arg_hint, "<goal>");
        CHECK_STR(out[1].cmd, "/compact");
        CHECK_STR(out[2].cmd, "/plan");
    }

#ifndef _WIN32
    /* 2. End-to-end async provider catalog fetch against mock Claude, Codex, and AGY CLIs */
    char dir[MCODE_PATH_MAX];
    make_temp_dir(dir, sizeof dir, "prov-cmds");

    char claude_mock[MCODE_PATH_MAX], codex_mock[MCODE_PATH_MAX], agy_mock[MCODE_PATH_MAX];
    char codex_stdin_log[MCODE_PATH_MAX], agy_stdin_log[MCODE_PATH_MAX];
    snprintf(claude_mock, sizeof claude_mock, "%s/mock-claude.sh", dir);
    snprintf(codex_mock, sizeof codex_mock, "%s/mock-codex.sh", dir);
    snprintf(agy_mock, sizeof agy_mock, "%s/mock-agy.sh", dir);
    snprintf(codex_stdin_log, sizeof codex_stdin_log, "%s/codex_in.log", dir);
    snprintf(agy_stdin_log, sizeof agy_stdin_log, "%s/agy_in.log", dir);

    write_exec_script(claude_mock,
        "#!/bin/sh\n"
        "while IFS= read -r line; do\n"
        "  case \"$line\" in\n"
        "    *'\"subtype\":\"initialize\"'*)\n"
        "      printf '%s\\n' '{\"type\":\"control_response\",\"response\":{\"subtype\":\"success\",\"request_id\":\"mcode_cmds\",\"response\":{\"commands\":[{\"name\":\"compact\",\"description\":\"Compact Claude session\",\"argumentHint\":\"[focus]\"},{\"name\":\"security-review\",\"description\":\"Audit pending changes\",\"argumentHint\":\"\"}]}}}'\n"
        "      exit 0\n"
        "      ;;\n"
        "  esac\n"
        "done\n");

    char codex_script[4096];
    snprintf(codex_script, sizeof codex_script,
        "#!/bin/sh\n"
        "while IFS= read -r line; do\n"
        "  printf '%%s\\n' \"$line\" >> '%s'\n"
        "  case \"$line\" in\n"
        "    *'\"method\":\"initialize\"'*)\n"
        "      printf '%%s\\n' '{\"id\":1,\"result\":{\"userAgent\":\"mock\"}}'\n"
        "      ;;\n"
        "    *'\"method\":\"skills/list\"'*)\n"
        "      printf '%%s\\n' '{\"id\":2,\"result\":{\"data\":[{\"cwd\":\".\",\"skills\":[{\"name\":\"animate\",\"description\":\"Smooth motion\",\"path\":\"/tmp/animate/SKILL.md\",\"enabled\":true}]}]}}'\n"
        "      exit 0\n"
        "      ;;\n"
        "    *'\"method\":\"thread/start\"'*)\n"
        "      printf '%%s\\n' '{\"id\":2,\"result\":{\"thread\":{\"id\":\"thr_1\"}}}'\n"
        "      ;;\n"
        "    *'\"method\":\"turn/start\"'*|*'\"method\":\"review/start\"'*)\n"
        "      printf '%%s\\n' '{\"id\":3,\"result\":{\"turn\":{\"id\":\"turn_1\"}}}'\n"
        "      printf '%%s\\n' '{\"method\":\"turn/completed\",\"params\":{\"threadId\":\"thr_1\",\"turn\":{\"id\":\"turn_1\",\"status\":\"completed\"}}}'\n"
        "      exit 0\n"
        "      ;;\n"
        "    *'\"method\":\"thread/compact/start\"'*)\n"
        "      printf '%%s\\n' '{\"id\":3,\"result\":{}}'\n"
        "      printf '%%s\\n' '{\"method\":\"item/completed\",\"params\":{\"item\":{\"type\":\"contextCompaction\",\"id\":\"c1\"}}}'\n"
        "      printf '%%s\\n' '{\"method\":\"thread/compacted\",\"params\":{\"threadId\":\"thr_1\"}}'\n"
        "      printf '%%s\\n' '{\"method\":\"turn/completed\",\"params\":{\"threadId\":\"thr_1\",\"turn\":{\"id\":\"turn_c\",\"status\":\"completed\"}}}'\n"
        "      exit 0\n"
        "      ;;\n"
        "    *'\"method\":\"thread/goal/set\"'*)\n"
        "      printf '%%s\\n' '{\"id\":3,\"result\":{\"goal\":{\"objective\":\"ship v2\",\"status\":\"active\"}}}'\n"
        "      exit 0\n"
        "      ;;\n"
        "    *'\"method\":\"thread/goal/get\"'*)\n"
        "      printf '%%s\\n' '{\"id\":3,\"result\":{\"goal\":{\"objective\":\"ship v2\",\"status\":\"active\"}}}'\n"
        "      exit 0\n"
        "      ;;\n"
        "    *'\"method\":\"thread/goal/clear\"'*)\n"
        "      printf '%%s\\n' '{\"id\":3,\"result\":{\"cleared\":true}}'\n"
        "      exit 0\n"
        "      ;;\n"
        "    *'\"method\":\"thread/shellCommand\"'*)\n"
        "      printf '%%s\\n' '{\"id\":3,\"result\":{}}'\n"
        "      printf '%%s\\n' '{\"method\":\"turn/completed\",\"params\":{\"threadId\":\"thr_1\",\"turn\":{\"id\":\"turn_s\",\"status\":\"completed\"}}}'\n"
        "      exit 0\n"
        "      ;;\n"
        "    *'\"method\":\"mcpServerStatus/list\"'*)\n"
        "      printf '%%s\\n' '{\"id\":3,\"result\":{\"data\":[{\"name\":\"node_repl\",\"runtimeStatus\":\"connected\",\"authStatus\":\"unsupported\",\"tools\":{\"js\":{},\"js_reset\":{}}}]}}'\n"
        "      exit 0\n"
        "      ;;\n"
        "  esac\n"
        "done\n", codex_stdin_log);
    write_exec_script(codex_mock, codex_script);

    char agy_script[2048];
    snprintf(agy_script, sizeof agy_script,
        "#!/bin/sh\n"
        "while IFS= read -r line; do\n"
        "  printf '%%s\\n' \"$line\" >> '%s'\n"
        "  case \"$line\" in\n"
        "    *'\"method\":\"initialize\"'*)\n"
        "      printf '%%s\\n' '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"protocolVersion\":1}}'\n"
        "      ;;\n"
        "    *'\"method\":\"session/new\"'*)\n"
        "      printf '%%s\\n' '{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"sessionId\":\"agy_s1\"}}'\n"
        "      printf '%%s\\n' '{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"agy_s1\",\"update\":{\"sessionUpdate\":\"available_commands_update\",\"availableCommands\":[{\"name\":\"goal\",\"description\":\"Run until done\"},{\"name\":\"boost\",\"description\":\"Multi-agent boost\"}]}}}'\n"
        "      ;;\n"
        "    *'\"method\":\"session/prompt\"'*)\n"
        "      printf '%%s\\n' '{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":{\"stopReason\":\"end_turn\"}}'\n"
        "      exit 0\n"
        "      ;;\n"
        "    *'\"method\":\"session/close\"'*)\n"
        "      exit 0\n"
        "      ;;\n"
        "  esac\n"
        "done\n", agy_stdin_log);
    write_exec_script(agy_mock, agy_script);

    mcode_cli_status clis;
    memset(&clis, 0, sizeof clis);
    clis.available[APP_AGENT_CLAUDE] = true;
    clis.available[APP_AGENT_CODEX] = true;
    clis.available[APP_AGENT_AGY] = true;
    snprintf(clis.resolved_path[APP_AGENT_CLAUDE], sizeof clis.resolved_path[APP_AGENT_CLAUDE], "%s", claude_mock);
    snprintf(clis.resolved_path[APP_AGENT_CODEX], sizeof clis.resolved_path[APP_AGENT_CODEX], "%s", codex_mock);
    snprintf(clis.resolved_path[APP_AGENT_AGY], sizeof clis.resolved_path[APP_AGENT_AGY], "%s", agy_mock);

    mcode_command_catalog cat;
    mcode_command_catalog_init(&cat);
    mcode_command_catalog_refresh(&cat, &clis, APP_AGENT_CLAUDE, dir);
    mcode_command_catalog_refresh(&cat, &clis, APP_AGENT_CODEX, dir);
    mcode_command_catalog_refresh(&cat, &clis, APP_AGENT_AGY, dir);
    for (int w = 0; w < 400 && mcode_command_catalog_is_loading(&cat); ++w) {
        usleep(10000);
        (void)mcode_command_catalog_poll(&cat, &clis);
    }
    CHECK(!mcode_command_catalog_is_loading(&cat));
    CHECK(cat.loaded[APP_AGENT_CLAUDE] && cat.count[APP_AGENT_CLAUDE] == 2);
    CHECK(cat.loaded[APP_AGENT_CODEX] && cat.count[APP_AGENT_CODEX] == n_cx_bi + 1);
    CHECK(cat.loaded[APP_AGENT_AGY] && cat.count[APP_AGENT_AGY] == 2);
    if (cat.count[APP_AGENT_CLAUDE] == 2) CHECK_STR(cat.items[APP_AGENT_CLAUDE][0].cmd, "/compact");
    if (cat.count[APP_AGENT_CODEX] == n_cx_bi + 1) {
        CHECK_STR(cat.items[APP_AGENT_CODEX][0].cmd, "/review");
        CHECK_STR(cat.items[APP_AGENT_CODEX][n_cx_bi].cmd, "/animate");
        CHECK_STR(cat.items[APP_AGENT_CODEX][n_cx_bi].skill_path, "/tmp/animate/SKILL.md");
    }
    if (cat.count[APP_AGENT_AGY] == 2) CHECK_STR(cat.items[APP_AGENT_AGY][0].cmd, "/goal");

    /* 3. Verify Codex skill invocation sends native UserInput::Skill JSON */
    remove(codex_stdin_log);
    app_settings st;
    memset(&st, 0, sizeof st);
    snprintf(st.mcode.codex_bin, sizeof st.mcode.codex_bin, "%s", codex_mock);
    snprintf(st.mcode.agy_bin, sizeof st.mcode.agy_bin, "%s", agy_mock);

    mcode_project proj;
    memset(&proj, 0, sizeof proj);
    snprintf(proj.path, sizeof proj.path, "%s", dir);
    snprintf(proj.custom_instructions, sizeof proj.custom_instructions, "Keep diffs small.");

    mcode_thread cx_t;
    memset(&cx_t, 0, sizeof cx_t);
    cx_t.agent = APP_AGENT_CODEX;
    snprintf(cx_t.workdir, sizeof cx_t.workdir, "%s", dir);
    char err[160] = "";
    mcode_agent_run *cx_run = mcode_agent_start_ex(&cx_t, &st, NULL, &cat,
                                                   "/animate make popover bouncy",
                                                   NULL, 0, err, sizeof err);
    CHECK(cx_run != NULL);
    if (cx_run) {
        bool fin = false;
        for (int w = 0; w < 300 && !fin; ++w) {
            usleep(10000);
            (void)mcode_agent_poll(cx_run, &cx_t, NULL, &cat, &fin);
        }
        CHECK(fin);
        mcode_agent_destroy(cx_run);
        cx_t.active_run = NULL;
    }
    mcode_thread_free(&cx_t);

    FILE *lf = fopen(codex_stdin_log, "rb");
    CHECK(lf != NULL);
    if (lf) {
        char buf[4096] = "";
        size_t nr = fread(buf, 1, sizeof buf - 1, lf);
        buf[nr] = '\0';
        fclose(lf);
        CHECK(strstr(buf, "\"type\":\"skill\"") != NULL);
        CHECK(strstr(buf, "\"name\":\"animate\"") != NULL);
        CHECK(strstr(buf, "\"path\":\"/tmp/animate/SKILL.md\"") != NULL);
        CHECK(strstr(buf, "\"text\":\"make popover bouncy\"") != NULL);
    }

    /* 3b. Verify Codex native RPC commands */
    struct {
        const char *prompt;
        const char *expect_wire_a;
        const char *expect_wire_b;
        const char *expect_text;
        bool expect_no_thread_start;
    } cx_cases[] = {
        { "/review", "\"method\":\"review/start\"", "\"type\":\"uncommittedChanges\"", NULL, false },
        { "/review base main", "\"method\":\"review/start\"", "\"branch\":\"main\"", NULL, false },
        { "/review commit abc1234", "\"method\":\"review/start\"", "\"sha\":\"abc1234\"", NULL, false },
        { "/review check leaks", "\"method\":\"review/start\"", "\"instructions\":\"check leaks\"", NULL, false },
        { "/compact", "\"method\":\"thread/compact/start\"", "\"threadId\":\"thr_1\"", NULL, false },
        { "/goal ship v2", "\"method\":\"thread/goal/set\"", "\"objective\":\"ship v2\"", "ship v2", false },
        { "/goal", "\"method\":\"thread/goal/get\"", "\"threadId\":\"thr_1\"", "ship v2", false },
        { "/goal clear", "\"method\":\"thread/goal/clear\"", "\"origin\":\"user\"", NULL, false },
        { "/shell echo hi", "\"method\":\"thread/shellCommand\"", "\"command\":\"echo hi\"", NULL, false },
        { "/mcp", "\"method\":\"mcpServerStatus/list\"", "\"detail\":\"toolsAndAuthOnly\"", "node_repl", true },
        { "/init", "\"method\":\"turn/start\"", "AGENTS.md", NULL, false },
    };
    for (size_t ci = 0; ci < sizeof cx_cases / sizeof cx_cases[0]; ++ci) {
        remove(codex_stdin_log);
        mcode_thread ct;
        memset(&ct, 0, sizeof ct);
        ct.agent = APP_AGENT_CODEX;
        snprintf(ct.workdir, sizeof ct.workdir, "%s", dir);
        mcode_agent_run *cr = mcode_agent_start_ex(&ct, &st, NULL, &cat,
                                                   cx_cases[ci].prompt, NULL, 0, err, sizeof err);
        CHECK(cr != NULL);
        if (cr) {
            bool fin = false;
            for (int w = 0; w < 300 && !fin; ++w) {
                usleep(10000);
                (void)mcode_agent_poll(cr, &ct, NULL, &cat, &fin);
            }
            CHECK(fin);
            mcode_agent_destroy(cr);
            ct.active_run = NULL;
        }
        CHECK(ct.turn_count == 1);
        if (ct.turn_count == 1) {
            CHECK_STR(mcode_str_cstr(&ct.turns[0].prompt), cx_cases[ci].prompt);
            if (strcmp(cx_cases[ci].prompt, "/compact") == 0) {
                int notices = 0;
                for (int bi = 0; bi < ct.turns[0].block_count; ++bi) {
                    if (ct.turns[0].blocks[bi].kind == MCODE_BLOCK_NOTICE) ++notices;
                }
                CHECK(notices == 1);
            }
            if (cx_cases[ci].expect_text) {
                bool found = false;
                for (int bi = 0; bi < ct.turns[0].block_count; ++bi) {
                    if (ct.turns[0].blocks[bi].kind == MCODE_BLOCK_TEXT &&
                        strstr(mcode_str_cstr(&ct.turns[0].blocks[bi].text), cx_cases[ci].expect_text)) {
                        found = true;
                        break;
                    }
                }
                CHECK(found);
            }
        }
        mcode_thread_free(&ct);

        FILE *cf = fopen(codex_stdin_log, "rb");
        CHECK(cf != NULL);
        if (cf) {
            char cbuf[4096] = "";
            size_t cnr = fread(cbuf, 1, sizeof cbuf - 1, cf);
            cbuf[cnr] = '\0';
            fclose(cf);
            CHECK(strstr(cbuf, cx_cases[ci].expect_wire_a) != NULL);
            CHECK(strstr(cbuf, cx_cases[ci].expect_wire_b) != NULL);
            if (cx_cases[ci].expect_no_thread_start) {
                CHECK(strstr(cbuf, "\"method\":\"thread/start\"") == NULL);
            }
        }
    }

    /* Blank /shell fails cleanly with usage error without adding a turn */
    {
        mcode_thread ct;
        memset(&ct, 0, sizeof ct);
        ct.agent = APP_AGENT_CODEX;
        snprintf(ct.workdir, sizeof ct.workdir, "%s", dir);
        err[0] = '\0';
        mcode_agent_run *cr = mcode_agent_start_ex(&ct, &st, NULL, &cat,
                                                   "/shell   ", NULL, 0, err, sizeof err);
        CHECK(cr == NULL);
        CHECK(strstr(err, "/shell") != NULL);
        CHECK(ct.turn_count == 0);
        mcode_thread_free(&ct);
    }

    /* 4. Verify AGY slash command preserves leading `/plan` before custom instructions */
    remove(agy_stdin_log);
    mcode_thread ag_t;
    memset(&ag_t, 0, sizeof ag_t);
    ag_t.agent = APP_AGENT_AGY;
    snprintf(ag_t.workdir, sizeof ag_t.workdir, "%s", dir);
    mcode_agent_run *ag_run = mcode_agent_start_ex(&ag_t, &st, &proj, &cat,
                                                   "/plan build auth",
                                                   NULL, 0, err, sizeof err);
    CHECK(ag_run != NULL);
    if (ag_run) {
        bool fin = false;
        for (int w = 0; w < 300 && !fin; ++w) {
            usleep(10000);
            (void)mcode_agent_poll(ag_run, &ag_t, NULL, &cat, &fin);
        }
        CHECK(fin);
        mcode_agent_destroy(ag_run);
        ag_t.active_run = NULL;
    }
    mcode_thread_free(&ag_t);

    lf = fopen(agy_stdin_log, "rb");
    CHECK(lf != NULL);
    if (lf) {
        char buf[4096] = "";
        size_t nr = fread(buf, 1, sizeof buf - 1, lf);
        buf[nr] = '\0';
        fclose(lf);
        CHECK(strstr(buf, "\"text\":\"/plan build auth\\n\\n[Custom Instructions]") != NULL);
    }

    mcode_command_catalog_forget_skill(&cat, MCODE_SKILLS_SHARED, "/tmp/animate/SKILL.md");
    CHECK(cat.count[APP_AGENT_CODEX] == n_cx_bi);
    mcode_command_catalog_forget_skill(&cat, MCODE_SKILLS_CLAUDE, "/tmp/check/SKILL.md");
    CHECK(!cat.loaded[APP_AGENT_CLAUDE] && !cat.count[APP_AGENT_CLAUDE]);
    mcode_command_catalog_free(&cat);
#endif
}

static void test_text_gen_resolution_and_dispatch(void) {
    app_settings s;
    memset(&s, 0, sizeof s);
    s.mcode.default_agent = APP_AGENT_CLAUDE;
    snprintf(s.mcode.default_claude_model, sizeof s.mcode.default_claude_model, "sonnet");
    snprintf(s.mcode.default_codex_model, sizeof s.mcode.default_codex_model, "gpt-5.4");
    snprintf(s.mcode.default_agy_model, sizeof s.mcode.default_agy_model, "gemini-4-neon-high");

    mcode_cli_status clis;
    memset(&clis, 0, sizeof clis);
    clis.available[APP_AGENT_CLAUDE] = true;
    clis.available[APP_AGENT_CODEX] = true;
    clis.available[APP_AGENT_AGY] = true;

    mcode_thread t;
    memset(&t, 0, sizeof t);
    t.agent = APP_AGENT_CODEX;
    snprintf(t.model, sizeof t.model, "gpt-5.3-codex");

    app_agent_kind ag = APP_AGENT_CLAUDE;
    char model[APP_MODEL_NAME_MAX] = "";
    char effort[APP_EFFORT_NAME_MAX] = "";
    bool explicit_model = false;

    /* 1. Default (Follow active thread): inherits active thread's agent & model */
    s.mcode.text_gen_agent = APP_TEXT_GEN_FOLLOW_THREAD;
    s.mcode.text_gen_model[0] = '\0';
    s.mcode.text_gen_effort[0] = '\0';
    CHECK(mcode_agent_resolve_text_gen(&s, &clis, &t, false, &ag, model, sizeof model,
                                       effort, sizeof effort, &explicit_model));
    CHECK(ag == APP_AGENT_CODEX);
    CHECK_STR(model, "gpt-5.3-codex");
    CHECK_STR(effort, "");
    CHECK(!explicit_model);

    /* 2. Follow active thread with NULL thread uses settings.default_agent */
    CHECK(mcode_agent_resolve_text_gen(&s, &clis, NULL, true, &ag, model, sizeof model,
                                       effort, sizeof effort, &explicit_model));
    CHECK(ag == APP_AGENT_CLAUDE);
    CHECK_STR(model, "sonnet");
    CHECK_STR(effort, "");
    CHECK(!explicit_model);

    /* 3. Dedicated provider + explicit model & effort (trimmed) overrides active thread */
    s.mcode.text_gen_agent = APP_TEXT_GEN_CLAUDE;
    snprintf(s.mcode.text_gen_model, sizeof s.mcode.text_gen_model, "  haiku  ");
    snprintf(s.mcode.text_gen_effort, sizeof s.mcode.text_gen_effort, "  high  ");
    CHECK(mcode_agent_resolve_text_gen(&s, &clis, &t, false, &ag, model, sizeof model,
                                       effort, sizeof effort, &explicit_model));
    CHECK(ag == APP_AGENT_CLAUDE);
    CHECK_STR(model, "haiku");
    CHECK_STR(effort, "high");
    CHECK(explicit_model);

    /* 4. Dedicated provider + blank/whitespace model falls back to that provider's default model */
    snprintf(s.mcode.text_gen_model, sizeof s.mcode.text_gen_model, "   ");
    snprintf(s.mcode.text_gen_effort, sizeof s.mcode.text_gen_effort, "   ");
    CHECK(mcode_agent_resolve_text_gen(&s, &clis, &t, false, &ag, model, sizeof model,
                                       effort, sizeof effort, &explicit_model));
    CHECK(ag == APP_AGENT_CLAUDE);
    CHECK_STR(model, "sonnet");
    CHECK_STR(effort, "");
    CHECK(!explicit_model);

    /* 5. Unavailable dedicated CLI falls back to active thread (titles) */
    s.mcode.text_gen_agent = APP_TEXT_GEN_AGY;
    snprintf(s.mcode.text_gen_model, sizeof s.mcode.text_gen_model, "gemini-3.8-flash-low");
    clis.available[APP_AGENT_AGY] = false;
    CHECK(mcode_agent_resolve_text_gen(&s, &clis, &t, false, &ag, model, sizeof model,
                                       effort, sizeof effort, &explicit_model));
    CHECK(ag == APP_AGENT_CODEX);
    CHECK_STR(model, "gpt-5.3-codex");
    CHECK_STR(effort, "");
    CHECK(!explicit_model);

    /* 6. Dedicated + active thread both unavailable: false for titles, falls back for commit msgs */
    clis.available[APP_AGENT_CODEX] = false;
    CHECK(!mcode_agent_resolve_text_gen(&s, &clis, &t, false, &ag, model, sizeof model,
                                        effort, sizeof effort, &explicit_model));
    CHECK(mcode_agent_resolve_text_gen(&s, &clis, &t, true, &ag, model, sizeof model,
                                       effort, sizeof effort, &explicit_model));
    CHECK(ag == APP_AGENT_CLAUDE);
    CHECK_STR(model, "sonnet");
    CHECK_STR(effort, "");
    CHECK(!explicit_model);

#ifndef _WIN32
    /* 7. Live subprocess verification: Claude thread generates title via dedicated Codex model,
     * and explicit AGY commit-msg model preserves its exact tier slug without --effort. */
    {
        char tmp_dir[MCODE_PATH_MAX];
        make_temp_dir(tmp_dir, sizeof tmp_dir, "textgen");

        char mock_codex[MCODE_PATH_MAX], codex_args[MCODE_PATH_MAX];
        char mock_agy[MCODE_PATH_MAX], agy_args[MCODE_PATH_MAX];
        snprintf(mock_codex, sizeof mock_codex, "%s/mock-codex.sh", tmp_dir);
        snprintf(codex_args, sizeof codex_args, "%s/codex.args", tmp_dir);
        snprintf(mock_agy, sizeof mock_agy, "%s/mock-agy.sh", tmp_dir);
        snprintf(agy_args, sizeof agy_args, "%s/agy.args", tmp_dir);

        FILE *f = fopen(mock_codex, "wb");
        CHECK(f != NULL);
        if (f) {
            fprintf(f,
                "#!/bin/sh\n"
                "printf '%%s\\n' \"$@\" > '%s'\n"
                "cat >/dev/null\n"
                "printf '{\"type\":\"item.completed\",\"item\":{\"type\":\"agent_message\",\"text\":\"Dedicated Codex Title\"}}\\n'\n",
                codex_args);
            fclose(f);
            (void)chmod(mock_codex, 0755);
        }

        f = fopen(mock_agy, "wb");
        CHECK(f != NULL);
        if (f) {
            fprintf(f,
                "#!/bin/sh\n"
                "printf '%%s\\n' \"$@\" > '%s'\n"
                "printf '{\"result\":\"feat: preserve explicit agy tier\"}\\n'\n",
                agy_args);
            fclose(f);
            (void)chmod(mock_agy, 0755);
        }

        mcode_model_catalog cat;
        mcode_model_catalog_init(&cat);

        app_settings run_s;
        memset(&run_s, 0, sizeof run_s);
        snprintf(run_s.mcode.claude_bin, sizeof run_s.mcode.claude_bin, "/nonexistent/claude-bin");
        snprintf(run_s.mcode.codex_bin, sizeof run_s.mcode.codex_bin, "%s", mock_codex);
        snprintf(run_s.mcode.agy_bin, sizeof run_s.mcode.agy_bin, "%s", mock_agy);
        run_s.mcode.text_gen_agent = APP_TEXT_GEN_CODEX;
        snprintf(run_s.mcode.text_gen_model, sizeof run_s.mcode.text_gen_model, "o4-mini");
        snprintf(run_s.mcode.text_gen_effort, sizeof run_s.mcode.text_gen_effort, "high");

        mcode_thread claude_t;
        memset(&claude_t, 0, sizeof claude_t);
        claude_t.agent = APP_AGENT_CLAUDE;
        snprintf(claude_t.model, sizeof claude_t.model, "opus");
        snprintf(claude_t.workdir, sizeof claude_t.workdir, "%s", tmp_dir);

        mcode_title_run *trun = mcode_agent_start_title(&claude_t, &run_s, &cat,
                                                        "Refactor HTTP retry logic");
        CHECK(trun != NULL);
        if (trun) {
            CHECK(mcode_agent_title_agent(trun) == APP_AGENT_CODEX);
            char out_title[160] = "";
            bool ok = false, done = false;
            for (int w = 0; w < 300 && !done; ++w) {
                usleep(10000);
                done = mcode_agent_poll_title(trun, out_title, sizeof out_title, &ok);
            }
            CHECK(done && ok);
            CHECK_STR(out_title, "Dedicated Codex Title");
            mcode_agent_title_destroy(trun);

            FILE *af = fopen(codex_args, "rb");
            CHECK(af != NULL);
            if (af) {
                char buf[1024] = "";
                size_t nr = fread(buf, 1, sizeof buf - 1, af);
                buf[nr] = '\0';
                fclose(af);
                CHECK(strstr(buf, "-m\no4-mini\n") != NULL);
                CHECK(strstr(buf, "model_reasoning_effort=\"high\"\n") != NULL);
            }
        }

        /* Explicit AGY model in commit-msg preserves -medium instead of downgrading to -low */
        mcode_commit_msg_run *crun = mcode_agent_start_commit_msg(
            APP_AGENT_AGY, "gemini-3.8-flash-medium", "", true, NULL, tmp_dir, &run_s, &cat,
            "diff --git a/a.c b/a.c\n+int x = 1;\n");
        CHECK(crun != NULL);
        if (crun) {
            CHECK(mcode_agent_commit_msg_agent(crun) == APP_AGENT_AGY);
            char out_msg[256] = "";
            bool ok = false, done = false;
            for (int w = 0; w < 300 && !done; ++w) {
                usleep(10000);
                done = mcode_agent_poll_commit_msg(crun, out_msg, sizeof out_msg, &ok);
            }
            CHECK(done && ok);
            CHECK_STR(out_msg, "feat: preserve explicit agy tier");
            mcode_agent_commit_msg_destroy(crun);

            FILE *af = fopen(agy_args, "rb");
            CHECK(af != NULL);
            if (af) {
                char buf[2048] = "";
                size_t nr = fread(buf, 1, sizeof buf - 1, af);
                buf[nr] = '\0';
                fclose(af);
                CHECK(strstr(buf, "--model\ngemini-3.8-flash-medium\n") != NULL);
                CHECK(strstr(buf, "--effort\n") == NULL);
            }
        }

        /* 8. Automatic fallback to current chat model at low effort when dedicated model fails */
        {
            char fail_codex[MCODE_PATH_MAX], empty_codex[MCODE_PATH_MAX], slow_codex[MCODE_PATH_MAX];
            char ok_claude[MCODE_PATH_MAX], same_claude[MCODE_PATH_MAX], fail_claude[MCODE_PATH_MAX];
            char fb_agy[MCODE_PATH_MAX];
            char claude_args[MCODE_PATH_MAX], agy_fb_args[MCODE_PATH_MAX];
            char claude_calls[MCODE_PATH_MAX], codex_calls[MCODE_PATH_MAX], stop_marker[MCODE_PATH_MAX];
            snprintf(fail_codex, sizeof fail_codex, "%s/fail-codex.sh", tmp_dir);
            snprintf(empty_codex, sizeof empty_codex, "%s/empty-codex.sh", tmp_dir);
            snprintf(slow_codex, sizeof slow_codex, "%s/slow-codex.sh", tmp_dir);
            snprintf(ok_claude, sizeof ok_claude, "%s/ok-claude.sh", tmp_dir);
            snprintf(same_claude, sizeof same_claude, "%s/same-claude.sh", tmp_dir);
            snprintf(fail_claude, sizeof fail_claude, "%s/fail-claude.sh", tmp_dir);
            snprintf(fb_agy, sizeof fb_agy, "%s/fb-agy.sh", tmp_dir);
            snprintf(claude_args, sizeof claude_args, "%s/claude-fb.args", tmp_dir);
            snprintf(agy_fb_args, sizeof agy_fb_args, "%s/agy-fb.args", tmp_dir);
            snprintf(claude_calls, sizeof claude_calls, "%s/claude.calls", tmp_dir);
            snprintf(codex_calls, sizeof codex_calls, "%s/codex.calls", tmp_dir);
            snprintf(stop_marker, sizeof stop_marker, "%s/stop.marker", tmp_dir);

            f = fopen(fail_codex, "wb");
            CHECK(f != NULL);
            if (f) {
                fprintf(f,
                    "#!/bin/sh\n"
                    "printf 'call\\n' >> '%s'\n"
                    "cat >/dev/null\n"
                    "echo 'model not found' >&2\n"
                    "exit 1\n",
                    codex_calls);
                fclose(f);
                (void)chmod(fail_codex, 0755);
            }

            f = fopen(empty_codex, "wb");
            CHECK(f != NULL);
            if (f) {
                fprintf(f, "#!/bin/sh\ncat >/dev/null\nexit 0\n");
                fclose(f);
                (void)chmod(empty_codex, 0755);
            }

            f = fopen(slow_codex, "wb");
            CHECK(f != NULL);
            if (f) {
                fprintf(f, "#!/bin/sh\ncat >/dev/null\nsleep 5\n");
                fclose(f);
                (void)chmod(slow_codex, 0755);
            }

            f = fopen(ok_claude, "wb");
            CHECK(f != NULL);
            if (f) {
                fprintf(f,
                    "#!/bin/sh\n"
                    "printf '%%s\\n' \"$@\" > '%s'\n"
                    "printf 'hit\\n' >> '%s'\n"
                    "cat >/dev/null\n"
                    "printf '{\"type\":\"result\",\"result\":\"Fallback Chat Title\"}\\n'\n",
                    claude_args, stop_marker);
                fclose(f);
                (void)chmod(ok_claude, 0755);
            }

            f = fopen(same_claude, "wb");
            CHECK(f != NULL);
            if (f) {
                fprintf(f,
                    "#!/bin/sh\n"
                    "cat >/dev/null\n"
                    "case \" $* \" in\n"
                    "  *\" --model bad-haiku \"*) echo 'unknown model' >&2; exit 1 ;;\n"
                    "  *\" --effort low --model opus \"*) printf '{\"type\":\"result\",\"result\":\"Same Provider Fallback\"}\\n'; exit 0 ;;\n"
                    "esac\n"
                    "exit 2\n");
                fclose(f);
                (void)chmod(same_claude, 0755);
            }

            f = fopen(fail_claude, "wb");
            CHECK(f != NULL);
            if (f) {
                fprintf(f,
                    "#!/bin/sh\n"
                    "printf 'call\\n' >> '%s'\n"
                    "cat >/dev/null\n"
                    "exit 1\n",
                    claude_calls);
                fclose(f);
                (void)chmod(fail_claude, 0755);
            }

            f = fopen(fb_agy, "wb");
            CHECK(f != NULL);
            if (f) {
                fprintf(f,
                    "#!/bin/sh\n"
                    "printf '%%s\\n' \"$@\" > '%s'\n"
                    "printf '{\"result\":\"fix: fallback agy low\"}\\n'\n",
                    agy_fb_args);
                fclose(f);
                (void)chmod(fb_agy, 0755);
            }

            /* 8a. Title: dedicated Codex exits non-zero -> falls back to active Claude thread at low effort */
            app_settings fb_s;
            memset(&fb_s, 0, sizeof fb_s);
            snprintf(fb_s.mcode.claude_bin, sizeof fb_s.mcode.claude_bin, "%s", ok_claude);
            snprintf(fb_s.mcode.codex_bin, sizeof fb_s.mcode.codex_bin, "%s", fail_codex);
            snprintf(fb_s.mcode.agy_bin, sizeof fb_s.mcode.agy_bin, "%s", fb_agy);
            fb_s.mcode.text_gen_agent = APP_TEXT_GEN_CODEX;
            snprintf(fb_s.mcode.text_gen_model, sizeof fb_s.mcode.text_gen_model, "bad-codex");
            snprintf(fb_s.mcode.text_gen_effort, sizeof fb_s.mcode.text_gen_effort, "high");
            (void)remove(codex_calls);
            (void)remove(stop_marker);
            (void)remove(claude_args);

            mcode_title_run *fb_trun = mcode_agent_start_title(&claude_t, &fb_s, &cat,
                                                               "Add retry fallback");
            CHECK(fb_trun != NULL);
            if (fb_trun) {
                CHECK(mcode_agent_title_agent(fb_trun) == APP_AGENT_CODEX);
                char out_title[160] = "";
                bool ok = false, done = false;
                for (int w = 0; w < 300 && !done; ++w) {
                    usleep(10000);
                    done = mcode_agent_poll_title(fb_trun, out_title, sizeof out_title, &ok);
                }
                CHECK(done && ok);
                CHECK_STR(out_title, "Fallback Chat Title");
                CHECK(mcode_agent_title_agent(fb_trun) == APP_AGENT_CLAUDE);
                mcode_agent_title_destroy(fb_trun);

                FILE *af = fopen(claude_args, "rb");
                CHECK(af != NULL);
                if (af) {
                    char buf[1024] = "";
                    size_t nr = fread(buf, 1, sizeof buf - 1, af);
                    buf[nr] = '\0';
                    fclose(af);
                    CHECK(strstr(buf, "--model\nopus\n") != NULL);
                    CHECK(strstr(buf, "--effort\nlow\n") != NULL);
                }
            }

            /* 8b. Commit msg: Codex exits 0 with empty stdout -> falls back to active AGY thread downgraded to -low */
            snprintf(fb_s.mcode.codex_bin, sizeof fb_s.mcode.codex_bin, "%s", empty_codex);
            mcode_thread agy_t;
            memset(&agy_t, 0, sizeof agy_t);
            agy_t.agent = APP_AGENT_AGY;
            snprintf(agy_t.model, sizeof agy_t.model, "gemini-4-neon-high");
            snprintf(agy_t.workdir, sizeof agy_t.workdir, "%s", tmp_dir);
            (void)remove(agy_fb_args);

            mcode_commit_msg_run *fb_crun = mcode_agent_start_commit_msg(
                APP_AGENT_CODEX, "o4-mini", "high", true, &agy_t, tmp_dir, &fb_s, &cat,
                "diff --git a/a.c b/a.c\n+int y = 2;\n");
            CHECK(fb_crun != NULL);
            if (fb_crun) {
                CHECK(mcode_agent_commit_msg_agent(fb_crun) == APP_AGENT_CODEX);
                char out_msg[256] = "";
                bool ok = false, done = false;
                for (int w = 0; w < 300 && !done; ++w) {
                    usleep(10000);
                    done = mcode_agent_poll_commit_msg(fb_crun, out_msg, sizeof out_msg, &ok);
                }
                CHECK(done && ok);
                CHECK_STR(out_msg, "fix: fallback agy low");
                CHECK(mcode_agent_commit_msg_agent(fb_crun) == APP_AGENT_AGY);
                mcode_agent_commit_msg_destroy(fb_crun);

                FILE *af = fopen(agy_fb_args, "rb");
                CHECK(af != NULL);
                if (af) {
                    char buf[2048] = "";
                    size_t nr = fread(buf, 1, sizeof buf - 1, af);
                    buf[nr] = '\0';
                    fclose(af);
                    CHECK(strstr(buf, "--model\ngemini-4-neon-low\n") != NULL);
                    CHECK(strstr(buf, "--effort\n") == NULL);
                }
            }

            /* 8c. Same-provider fallback: dedicated Claude bad-haiku (high) -> active Claude opus (low) */
            snprintf(fb_s.mcode.claude_bin, sizeof fb_s.mcode.claude_bin, "%s", same_claude);
            fb_s.mcode.text_gen_agent = APP_TEXT_GEN_CLAUDE;
            snprintf(fb_s.mcode.text_gen_model, sizeof fb_s.mcode.text_gen_model, "bad-haiku");
            snprintf(fb_s.mcode.text_gen_effort, sizeof fb_s.mcode.text_gen_effort, "high");

            mcode_title_run *same_trun = mcode_agent_start_title(&claude_t, &fb_s, &cat,
                                                                 "Fix cache invalidation");
            CHECK(same_trun != NULL);
            if (same_trun) {
                char out_title[160] = "";
                bool ok = false, done = false;
                for (int w = 0; w < 300 && !done; ++w) {
                    usleep(10000);
                    done = mcode_agent_poll_title(same_trun, out_title, sizeof out_title, &ok);
                }
                CHECK(done && ok);
                CHECK_STR(out_title, "Same Provider Fallback");
                mcode_agent_title_destroy(same_trun);
            }

            /* 8d. Follow-active-thread does NOT retry the exact same failing call twice */
            snprintf(fb_s.mcode.claude_bin, sizeof fb_s.mcode.claude_bin, "%s", fail_claude);
            fb_s.mcode.text_gen_agent = APP_TEXT_GEN_FOLLOW_THREAD;
            fb_s.mcode.text_gen_model[0] = '\0';
            fb_s.mcode.text_gen_effort[0] = '\0';
            (void)remove(claude_calls);

            mcode_title_run *noretry_trun = mcode_agent_start_title(&claude_t, &fb_s, &cat,
                                                                    "Should not double run");
            CHECK(noretry_trun != NULL);
            if (noretry_trun) {
                char out_title[160] = "";
                bool ok = true, done = false;
                for (int w = 0; w < 300 && !done; ++w) {
                    usleep(10000);
                    done = mcode_agent_poll_title(noretry_trun, out_title, sizeof out_title, &ok);
                }
                CHECK(done && !ok);
                mcode_agent_title_destroy(noretry_trun);

                int lines = 0;
                FILE *cf = fopen(claude_calls, "rb");
                CHECK(cf != NULL);
                if (cf) {
                    int ch;
                    while ((ch = fgetc(cf)) != EOF) {
                        if (ch == '\n') ++lines;
                    }
                    fclose(cf);
                }
                CHECK(lines == 1);
            }

            /* 8e. Explicit user stop suppresses fallback */
            snprintf(fb_s.mcode.claude_bin, sizeof fb_s.mcode.claude_bin, "%s", ok_claude);
            snprintf(fb_s.mcode.codex_bin, sizeof fb_s.mcode.codex_bin, "%s", slow_codex);
            fb_s.mcode.text_gen_agent = APP_TEXT_GEN_CODEX;
            snprintf(fb_s.mcode.text_gen_model, sizeof fb_s.mcode.text_gen_model, "o4-mini");
            (void)remove(stop_marker);

            mcode_title_run *stop_trun = mcode_agent_start_title(&claude_t, &fb_s, &cat,
                                                                 "Canceled request");
            CHECK(stop_trun != NULL);
            if (stop_trun) {
                usleep(30000);
                mcode_agent_title_stop(stop_trun);
                char out_title[160] = "";
                bool ok = true, done = false;
                for (int w = 0; w < 300 && !done; ++w) {
                    usleep(10000);
                    done = mcode_agent_poll_title(stop_trun, out_title, sizeof out_title, &ok);
                }
                CHECK(done && !ok);
                mcode_agent_title_destroy(stop_trun);
                FILE *mf = fopen(stop_marker, "rb");
                CHECK(mf == NULL);
                if (mf) fclose(mf);
            }

            /* 8f. Both primary and fallback fail cleanly with exactly 1 attempt each */
            snprintf(fb_s.mcode.claude_bin, sizeof fb_s.mcode.claude_bin, "%s", fail_claude);
            snprintf(fb_s.mcode.codex_bin, sizeof fb_s.mcode.codex_bin, "%s", fail_codex);
            fb_s.mcode.text_gen_agent = APP_TEXT_GEN_CODEX;
            snprintf(fb_s.mcode.text_gen_model, sizeof fb_s.mcode.text_gen_model, "bad-codex");
            (void)remove(codex_calls);
            (void)remove(claude_calls);

            mcode_title_run *bothfail = mcode_agent_start_title(&claude_t, &fb_s, &cat,
                                                                "Both fail");
            CHECK(bothfail != NULL);
            if (bothfail) {
                char out_title[160] = "";
                bool ok = true, done = false;
                for (int w = 0; w < 300 && !done; ++w) {
                    usleep(10000);
                    done = mcode_agent_poll_title(bothfail, out_title, sizeof out_title, &ok);
                }
                CHECK(done && !ok);
                mcode_agent_title_destroy(bothfail);

                int codex_n = 0, claude_n = 0;
                FILE *cf = fopen(codex_calls, "rb");
                if (cf) {
                    int ch;
                    while ((ch = fgetc(cf)) != EOF) if (ch == '\n') ++codex_n;
                    fclose(cf);
                }
                cf = fopen(claude_calls, "rb");
                if (cf) {
                    int ch;
                    while ((ch = fgetc(cf)) != EOF) if (ch == '\n') ++claude_n;
                    fclose(cf);
                }
                CHECK(codex_n == 1 && claude_n == 1);
            }
        }

        mcode_model_catalog_free(&cat);
    }
#endif
}

static void test_external_editor_and_detached_launch(void) {
    /* Preset & action labels */
    CHECK_STR(mcode_editor_preset_label(APP_EDITOR_VSCODE), "VS Code");
    CHECK_STR(mcode_editor_preset_label(APP_EDITOR_CURSOR), "Cursor");
    CHECK_STR(mcode_editor_preset_label(APP_EDITOR_ZED), "Zed");
    CHECK_STR(mcode_editor_preset_label(APP_EDITOR_NEOVIM), "Neovim");
    CHECK_STR(mcode_editor_preset_label(APP_EDITOR_CUSTOM), "Custom");

    app_settings s;
    memset(&s, 0, sizeof s);
    char lbl[64] = "";
    s.mcode.external_editor = APP_EDITOR_AUTO;
    mcode_editor_action_label(&s, APP_EDITOR_CURSOR, lbl, sizeof lbl);
    CHECK_STR(lbl, "Open in Cursor");
    mcode_editor_action_label(&s, APP_EDITOR_AUTO, lbl, sizeof lbl);
    CHECK_STR(lbl, "Open in External Editor");
    s.mcode.external_editor = APP_EDITOR_ZED;
    mcode_editor_action_label(&s, APP_EDITOR_CURSOR, lbl, sizeof lbl);
    CHECK_STR(lbl, "Open in Zed");

    /* Custom command parsing: implicit path append, placeholders, quoting, errors */
    s.mcode.external_editor = APP_EDITOR_CUSTOM;
    mcode_editor_plan plan;

    s.mcode.external_editor_cmd[0] = '\0';
    CHECK(!mcode_editor_build_plan(&s, APP_EDITOR_AUTO, "/tmp/demo.c", "/tmp", 12, false, &plan));
    CHECK(plan.error[0] != '\0');

    snprintf(s.mcode.external_editor_cmd, sizeof s.mcode.external_editor_cmd, "\"unclosed");
    CHECK(!mcode_editor_build_plan(&s, APP_EDITOR_AUTO, "/tmp/demo.c", "/tmp", 12, false, &plan));
    CHECK(strstr(plan.error, "quote") != NULL);

    snprintf(s.mcode.external_editor_cmd, sizeof s.mcode.external_editor_cmd, "/usr/bin/my-ed --reuse");
    CHECK(mcode_editor_build_plan(&s, APP_EDITOR_AUTO, "/tmp/demo.c", "/tmp", 12, false, &plan));
    CHECK(plan.resolved == APP_EDITOR_CUSTOM && !plan.run_in_terminal);
    CHECK(plan.argc == 3);
    CHECK_STR(plan.args[0], "/usr/bin/my-ed");
    CHECK_STR(plan.args[1], "--reuse");
    CHECK_STR(plan.args[2], "/tmp/demo.c");

    snprintf(s.mcode.external_editor_cmd, sizeof s.mcode.external_editor_cmd,
             "\"/opt/My Editor/bin\" --goto {path}:{line} --root {workdir}");
    CHECK(mcode_editor_build_plan(&s, APP_EDITOR_AUTO, "/repo/src/a.c", "/repo", 42, false, &plan));
    CHECK(plan.argc == 5);
    CHECK_STR(plan.args[0], "/opt/My Editor/bin");
    CHECK_STR(plan.args[1], "--goto");
    CHECK_STR(plan.args[2], "/repo/src/a.c:42");
    CHECK_STR(plan.args[3], "--root");
    CHECK_STR(plan.args[4], "/repo");

    /* Missing binary fails cleanly */
    char err[256] = "";
    const char *bad_argv[] = { "/nonexistent/mcode-missing-editor-bin", "/tmp", NULL };
    CHECK(!mcode_proc_launch_detached(bad_argv, NULL, err, sizeof err));
    CHECK(err[0] != '\0');

#ifndef _WIN32
    /* Real detached launch via mock script: verifies cwd + argv without blocking */
    char tmp_dir[MCODE_PATH_MAX];
    make_temp_dir(tmp_dir, sizeof tmp_dir, "editor-launch");
    char script[MCODE_PATH_MAX], marker[MCODE_PATH_MAX];
    snprintf(script, sizeof script, "%s/mock-ed.sh", tmp_dir);
    snprintf(marker, sizeof marker, "%s/launched.txt", tmp_dir);
    FILE *f = fopen(script, "wb");
    CHECK(f != NULL);
    if (f) {
        fprintf(f,
            "#!/bin/sh\n"
            "{\n"
            "  pwd\n"
            "  for a in \"$@\"; do printf 'ARG:%%s\\n' \"$a\"; done\n"
            "} > '%s.tmp' && mv '%s.tmp' '%s'\n",
            marker, marker, marker);
        fclose(f);
        (void)chmod(script, 0755);
    }

    snprintf(s.mcode.external_editor_cmd, sizeof s.mcode.external_editor_cmd,
             "'%s' --goto {path}:{line}", script);
    CHECK(mcode_editor_build_plan(&s, APP_EDITOR_AUTO, "/repo/main.c", tmp_dir, 77, false, &plan));
    const char *argv[MCODE_EDITOR_MAX_ARGS + 1];
    for (int i = 0; i < plan.argc; ++i) argv[i] = plan.args[i];
    argv[plan.argc] = NULL;
    CHECK(mcode_proc_launch_detached(argv, tmp_dir, err, sizeof err));

    bool found_marker = false;
    for (int w = 0; w < 200; ++w) {
        FILE *mf = fopen(marker, "rb");
        if (mf) {
            char buf[1024] = "";
            size_t nr = fread(buf, 1, sizeof buf - 1, mf);
            buf[nr] = '\0';
            fclose(mf);
            CHECK(strstr(buf, "ARG:--goto\n") != NULL);
            CHECK(strstr(buf, "ARG:/repo/main.c:77\n") != NULL);
            found_marker = true;
            break;
        }
        usleep(10000);
    }
    CHECK(found_marker);
#endif
}

static void test_mcp_config_translation(void) {
    const char *mcp_json =
        "{"
        "  \"mcpServers\": {"
        "    \"fs-tools\": {"
        "      \"command\": \"npx\","
        "      \"args\": [\"-y\", \"@modelcontextprotocol/server-filesystem\", \"/tmp/dir\"],"
        "      \"env\": {\"API_KEY\": \"secret\\\"1\"},"
        "      \"cwd\": \"/tmp/work\""
        "    },"
        "    \"my.http server\": {"
        "      \"url\": \"https://mcp.example.com/rpc\","
        "      \"headers\": {\"X-Api-Key\": \"tok123\"}"
        "    },"
        "    \"sse-srv\": {"
        "      \"type\": \"sse\","
        "      \"url\": \"https://mcp.example.com/sse\","
        "      \"http_headers\": {\"Authorization\": \"Bearer abc\"}"
        "    },"
        "    \"off-disabled\": {\"command\": \"echo\", \"disabled\": true},"
        "    \"off-enabled\": {\"command\": \"echo\", \"enabled\": false}"
        "  }"
        "}";

    /* 1. Codex -c TOML inline-table overrides */
    char *overrides[16];
    int n = mcode_agent_format_codex_mcp_overrides(mcp_json, strlen(mcp_json), overrides, 16);
    CHECK(n == 3);
    bool found_fs = false, found_http = false, found_sse = false;
    for (int i = 0; i < n; ++i) {
        if (strncmp(overrides[i], "mcp_servers.fs-tools={", 22) == 0) {
            found_fs = true;
            CHECK(strstr(overrides[i], "command=\"npx\"") != NULL);
            CHECK(strstr(overrides[i], "args=[\"-y\",\"@modelcontextprotocol/server-filesystem\",\"/tmp/dir\"]") != NULL);
            CHECK(strstr(overrides[i], "env={\"API_KEY\"=\"secret\\\"1\"}") != NULL);
            CHECK(strstr(overrides[i], "cwd=\"/tmp/work\"") != NULL);
        } else if (strncmp(overrides[i], "mcp_servers.my_http_server={", 28) == 0) {
            found_http = true;
            CHECK(strstr(overrides[i], "url=\"https://mcp.example.com/rpc\"") != NULL);
            CHECK(strstr(overrides[i], "http_headers={\"X-Api-Key\"=\"tok123\"}") != NULL);
        } else if (strncmp(overrides[i], "mcp_servers.sse-srv={", 21) == 0) {
            found_sse = true;
            CHECK(strstr(overrides[i], "url=\"https://mcp.example.com/sse\"") != NULL);
            CHECK(strstr(overrides[i], "http_headers={\"Authorization\"=\"Bearer abc\"}") != NULL);
        }
        free(overrides[i]);
    }
    CHECK(found_fs && found_http && found_sse);

    /* 2. Antigravity ACP mcpServers JSON array */
    char *acp_json = mcode_agent_build_acp_mcp_servers_json(mcp_json, strlen(mcp_json));
    CHECK(acp_json != NULL);
    if (acp_json) {
        yyjson_doc *doc = yyjson_read(acp_json, strlen(acp_json), 0);
        CHECK(doc != NULL);
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            CHECK(yyjson_is_arr(root) && yyjson_arr_size(root) == 3);
            bool saw_fs = false, saw_http = false, saw_sse = false;
            size_t idx, max;
            yyjson_val *item;
            yyjson_arr_foreach(root, idx, max, item) {
                const char *nm = yyjson_get_str(yyjson_obj_get(item, "name"));
                if (nm && strcmp(nm, "fs-tools") == 0) {
                    saw_fs = true;
                    CHECK_STR(yyjson_get_str(yyjson_obj_get(item, "command")), "npx");
                    CHECK(yyjson_arr_size(yyjson_obj_get(item, "args")) == 3);
                    yyjson_val *env = yyjson_obj_get(item, "env");
                    CHECK(yyjson_is_arr(env) && yyjson_arr_size(env) == 1);
                    yyjson_val *e0 = yyjson_arr_get_first(env);
                    CHECK_STR(yyjson_get_str(yyjson_obj_get(e0, "name")), "API_KEY");
                    CHECK_STR(yyjson_get_str(yyjson_obj_get(e0, "value")), "secret\"1");
                } else if (nm && strcmp(nm, "my.http server") == 0) {
                    saw_http = true;
                    CHECK_STR(yyjson_get_str(yyjson_obj_get(item, "type")), "http");
                    CHECK_STR(yyjson_get_str(yyjson_obj_get(item, "url")), "https://mcp.example.com/rpc");
                    yyjson_val *hdrs = yyjson_obj_get(item, "headers");
                    CHECK(yyjson_is_arr(hdrs) && yyjson_arr_size(hdrs) == 1);
                } else if (nm && strcmp(nm, "sse-srv") == 0) {
                    saw_sse = true;
                    CHECK_STR(yyjson_get_str(yyjson_obj_get(item, "type")), "sse");
                    CHECK_STR(yyjson_get_str(yyjson_obj_get(item, "url")), "https://mcp.example.com/sse");
                }
            }
            CHECK(saw_fs && saw_http && saw_sse);
            yyjson_doc_free(doc);
        }
        free(acp_json);
    }

    /* 3. Alternate root key "servers" also accepted */
    const char *alt_json = "{\"servers\":{\"local\":{\"command\":\"python3\"}}}";
    int alt_n = mcode_agent_format_codex_mcp_overrides(alt_json, strlen(alt_json), overrides, 16);
    CHECK(alt_n == 1);
    if (alt_n == 1) {
        CHECK(strstr(overrides[0], "mcp_servers.local={command=\"python3\"}") != NULL);
        free(overrides[0]);
    }
}

static void test_claude_models_and_usage_parsers(void) {
    /* 1. Dynamic Claude model list from control_response: initialize */
    const char *models_json =
        "{"
        "  \"type\": \"control_response\","
        "  \"response\": {"
        "    \"subtype\": \"success\","
        "    \"request_id\": \"mcode_models\","
        "    \"response\": {"
        "      \"models\": ["
        "        {\"value\":\"default\",\"resolvedModel\":\"claude-opus-4-7[1m]\",\"displayName\":\"Default\"},"
        "        {\"value\":\"opus[1m]\",\"resolvedModel\":\"claude-opus-4-7[1m]\","
        "         \"displayName\":\"Opus (1M context)\",\"description\":\"Opus 4.7 with 1M context\","
        "         \"supportsEffort\":true,\"supportedEffortLevels\":[\"low\",\"medium\",\"high\",\"xhigh\",\"max\"],"
        "         \"supportsFastMode\":true},"
        "        {\"value\":\"sonnet\",\"resolvedModel\":\"claude-sonnet-4-6\","
        "         \"displayName\":\"Sonnet 4.6\",\"description\":\"Everyday model\","
        "         \"supportedEffortLevels\":[\"low\",\"medium\",\"high\"]},"
        "        {\"value\":\"haiku\",\"resolvedModel\":\"claude-haiku-4-5\","
        "         \"displayName\":\"Haiku 4.5\",\"supportsEffort\":false,"
        "         \"supportedEffortLevels\":[\"low\"]}"
        "      ]"
        "    }"
        "  }"
        "}";
    mcode_model_option opts[16];
    char def_model[APP_MODEL_NAME_MAX] = "";
    int cnt = mcode_agent_parse_claude_models_json(models_json, strlen(models_json),
                                                   opts, 16, def_model, sizeof def_model);
    CHECK(cnt == 3);
    CHECK_STR(def_model, "opus[1m]");
    if (cnt == 3) {
        CHECK_STR(opts[0].id, "opus[1m]");
        CHECK_STR(opts[0].label, "Claude Opus (1M context)");
        CHECK(opts[0].context_window == 1000000);
        CHECK(opts[0].effort_count == 5);
        CHECK_STR(opts[0].efforts[4], "max");
        CHECK(!opts[0].supports_fast); /* Disabled unless SDK opt-in */

        CHECK_STR(opts[1].id, "sonnet");
        CHECK(opts[1].context_window == 200000);
        CHECK(opts[1].effort_count == 3);

        CHECK_STR(opts[2].id, "haiku");
        CHECK(opts[2].effort_count == 0);
    }

    /* 2. On-demand Claude rate limits from control_response: get_usage */
    const char *usage_json =
        "{"
        "  \"type\": \"control_response\","
        "  \"response\": {"
        "    \"subtype\": \"success\","
        "    \"request_id\": \"mcode_usage\","
        "    \"response\": {"
        "      \"subscription_type\": \"max\","
        "      \"rate_limits_available\": true,"
        "      \"rate_limits\": {"
        "        \"five_hour\": {\"utilization\": 42.5, \"resets_at\": \"2026-12-01T21:00:00Z\"},"
        "        \"seven_day\": {\"utilization\": 0.25, \"resets_at\": 1800000000}"
        "      }"
        "    }"
        "  }"
        "}";
    mcode_provider_quota q;
    memset(&q, 0, sizeof q);
    CHECK(mcode_agent_parse_claude_usage_json(usage_json, strlen(usage_json), &q));
    CHECK(q.available);
    CHECK_STR(q.plan, "max");
    CHECK(q.primary.available && q.primary.window_mins == 300);
    CHECK(q.primary.used_percent == 43);
    CHECK(q.primary.resets_at > 1700000000);
    CHECK(q.secondary.available && q.secondary.window_mins == 10080);
    CHECK(q.secondary.used_percent == 25);
    CHECK(q.secondary.resets_at == 1800000000);

    const char *unavail_json =
        "{\"type\":\"control_response\",\"response\":{\"subtype\":\"success\","
        "\"response\":{\"rate_limits_available\":false,\"rate_limits\":{}}}}";
    memset(&q, 0, sizeof q);
    CHECK(!mcode_agent_parse_claude_usage_json(unavail_json, strlen(unavail_json), &q));
}

static void test_native_fork_rewind_store_and_migration(void) {
    char tmp_dir[MCODE_PATH_MAX], v1_path[MCODE_PATH_MAX], v2_path[MCODE_PATH_MAX];
    make_temp_dir(tmp_dir, sizeof tmp_dir, "store-v2");
    snprintf(v1_path, sizeof v1_path, "%s/v1.db", tmp_dir);
    snprintf(v2_path, sizeof v2_path, "%s/v2.db", tmp_dir);

    /* 1. Explicit schema v1 -> v2 SQLite migration */
    sqlite3 *db = NULL;
    CHECK(sqlite3_open(v1_path, &db) == SQLITE_OK && db != NULL);
    if (db) {
        const char *v1_sql =
            "PRAGMA foreign_keys = ON;"
            "CREATE TABLE app_state ("
            "  id INTEGER PRIMARY KEY CHECK (id = 1),"
            "  selected_project_id TEXT NOT NULL DEFAULT '',"
            "  selected_thread_id TEXT NOT NULL DEFAULT '',"
            "  default_project_dir TEXT NOT NULL DEFAULT '',"
            "  sidebar_ratio REAL NOT NULL DEFAULT 0.21,"
            "  diff_ratio REAL NOT NULL DEFAULT 0.74,"
            "  right_split_ratio REAL NOT NULL DEFAULT 0.30,"
            "  terminal_ratio REAL NOT NULL DEFAULT 0.72,"
            "  show_sidebar INTEGER NOT NULL DEFAULT 1,"
            "  show_diff_panel INTEGER NOT NULL DEFAULT 1,"
            "  show_terminal_panel INTEGER NOT NULL DEFAULT 0,"
            "  diff_inline_mode INTEGER NOT NULL DEFAULT 0,"
            "  settled_expanded INTEGER NOT NULL DEFAULT 0,"
            "  changes_expanded INTEGER NOT NULL DEFAULT 1,"
            "  files_expanded INTEGER NOT NULL DEFAULT 1"
            ");"
            "CREATE TABLE projects ("
            "  id TEXT PRIMARY KEY, position INTEGER NOT NULL DEFAULT 0,"
            "  name TEXT NOT NULL DEFAULT '', path TEXT NOT NULL DEFAULT '',"
            "  default_branch TEXT NOT NULL DEFAULT '', remote_url TEXT NOT NULL DEFAULT '',"
            "  is_git_repo INTEGER NOT NULL DEFAULT 0, collapsed INTEGER NOT NULL DEFAULT 0,"
            "  custom_instructions TEXT NOT NULL DEFAULT '', env_vars TEXT NOT NULL DEFAULT '',"
            "  mcp_config_path TEXT NOT NULL DEFAULT '', actions_json TEXT NOT NULL DEFAULT '[]'"
            ");"
            "CREATE TABLE threads ("
            "  id TEXT PRIMARY KEY, position INTEGER NOT NULL DEFAULT 0,"
            "  project_id TEXT NOT NULL DEFAULT '', title TEXT NOT NULL DEFAULT '',"
            "  agent INTEGER NOT NULL DEFAULT 0, model TEXT NOT NULL DEFAULT '',"
            "  reasoning_effort TEXT NOT NULL DEFAULT '', speed_mode TEXT NOT NULL DEFAULT '',"
            "  permission_mode TEXT NOT NULL DEFAULT 'accept_edits',"
            "  auto_approve INTEGER NOT NULL DEFAULT 0, workdir TEXT NOT NULL DEFAULT '',"
            "  branch TEXT NOT NULL DEFAULT '', is_worktree INTEGER NOT NULL DEFAULT 0,"
            "  worktree_base TEXT NOT NULL DEFAULT '', session_id TEXT NOT NULL DEFAULT '',"
            "  state INTEGER NOT NULL DEFAULT 0, created_at INTEGER NOT NULL DEFAULT 0,"
            "  updated_at INTEGER NOT NULL DEFAULT 0, scroll_y REAL,"
            "  scroll_at_bottom INTEGER NOT NULL DEFAULT 0,"
            "  queued_messages_json TEXT NOT NULL DEFAULT '[]',"
            "  turn_count INTEGER NOT NULL DEFAULT 0, last_turn_failed INTEGER NOT NULL DEFAULT 0"
            ");"
            "CREATE TABLE turns ("
            "  thread_id TEXT NOT NULL REFERENCES threads(id) ON DELETE CASCADE,"
            "  turn_index INTEGER NOT NULL, prompt TEXT NOT NULL DEFAULT '',"
            "  prompt_images_json TEXT NOT NULL DEFAULT '[]',"
            "  created_at INTEGER NOT NULL DEFAULT 0, duration_sec REAL NOT NULL DEFAULT 0,"
            "  failed INTEGER NOT NULL DEFAULT 0, steered INTEGER NOT NULL DEFAULT 0,"
            "  input_tokens INTEGER NOT NULL DEFAULT 0, output_tokens INTEGER NOT NULL DEFAULT 0,"
            "  cached_tokens INTEGER NOT NULL DEFAULT 0, context_tokens INTEGER NOT NULL DEFAULT 0,"
            "  context_window INTEGER NOT NULL DEFAULT 0, cost_usd REAL NOT NULL DEFAULT 0,"
            "  checkpoint_tree TEXT NOT NULL DEFAULT '', plan_title TEXT NOT NULL DEFAULT '',"
            "  plan_steps_json TEXT NOT NULL DEFAULT '[]', blocks_json TEXT NOT NULL DEFAULT '[]',"
            "  PRIMARY KEY (thread_id, turn_index)"
            ");"
            "CREATE VIRTUAL TABLE thread_fts USING fts5(thread_id UNINDEXED, title, branch, project_name, body);"
            "INSERT INTO app_state(id, selected_project_id, selected_thread_id) VALUES(1, 'p1', 't1');"
            "INSERT INTO projects(id, position, name, path) VALUES('p1', 1, 'v1proj', '/tmp/v1proj');"
            "INSERT INTO threads(id, position, project_id, title, agent, session_id, turn_count) "
            "  VALUES('t1', 1, 'p1', 'Legacy v1 thread', 1, 'sess_v1', 1);"
            "INSERT INTO turns(thread_id, turn_index, prompt) VALUES('t1', 0, 'hello from v1');"
            "PRAGMA user_version = 1;";
        CHECK(sqlite3_exec(db, v1_sql, NULL, NULL, NULL) == SQLITE_OK);
        sqlite3_close(db);
    }

    mcode_store mig;
    mcode_store_init(&mig);
    CHECK(mcode_store_load(&mig, v1_path));
    CHECK(mig.thread_count == 1);
    if (mig.thread_count == 1) {
        CHECK_STR(mig.threads[0].title, "Legacy v1 thread");
        CHECK_STR(mig.threads[0].session_id, "sess_v1");
        CHECK(!mig.threads[0].session_fork_pending);
        CHECK(mcode_store_ensure_turns_loaded(&mig, &mig.threads[0]));
        CHECK(mig.threads[0].turn_count == 1);
        CHECK_STR(mcode_str_cstr(&mig.threads[0].turns[0].prompt), "hello from v1");
        CHECK_STR(mig.threads[0].turns[0].provider_turn_id, "");
    }
    mcode_store_free(&mig);

    /* 2. Codex native fork/partial-fork/rewind + SQLite v2 round-trip */
    mcode_store s;
    mcode_store_init(&s);
    mcode_project *p = mcode_store_add_project(&s, "/tmp/codex-fork", "codex-fork");
    CHECK(p != NULL);
    mcode_thread *orig = mcode_store_add_thread(&s, p, "Codex thread", APP_AGENT_CODEX,
                                                "gpt-5.4", false, "/tmp/codex-fork", "main");
    CHECK(orig != NULL);
    snprintf(orig->session_id, sizeof orig->session_id, "codex_sess_1");
    mcode_turn *ct1 = mcode_thread_add_turn(orig, "First step");
    snprintf(ct1->provider_turn_id, sizeof ct1->provider_turn_id, "turn_1");
    mcode_turn *ct2 = mcode_thread_add_turn(orig, "Second step");
    snprintf(ct2->provider_turn_id, sizeof ct2->provider_turn_id, "turn_2");

    /* Full Codex fork */
    mcode_thread *ff = mcode_store_fork_thread(&s, orig, -1, "Full Fork");
    CHECK(ff != NULL && ff->turn_count == 2);
    CHECK_STR(ff->session_id, "codex_sess_1");
    CHECK(ff->session_fork_pending);
    CHECK_STR(ff->fork_last_turn_id, "");
    CHECK_STR(ff->turns[1].provider_turn_id, "turn_2");

    /* Partial Codex fork preserves session_id + fork_last_turn_id */
    mcode_thread *pf = mcode_store_fork_thread(&s, orig, 1, "Partial Fork");
    CHECK(pf != NULL && pf->turn_count == 1);
    CHECK_STR(pf->session_id, "codex_sess_1");
    CHECK(pf->session_fork_pending);
    CHECK_STR(pf->fork_last_turn_id, "turn_1");

    /* Rewinding a pending-forked Codex thread narrows fork_last_turn_id */
    CHECK(mcode_store_truncate_turns(ff, 1));
    CHECK_STR(ff->session_id, "codex_sess_1");
    CHECK(ff->session_fork_pending);
    CHECK_STR(ff->fork_last_turn_id, "turn_1");
    CHECK_STR(ff->revert_before_turn_id, "");

    /* Rewinding a non-forked Codex thread sets revert_before_turn_id */
    orig = mcode_store_find_thread(&s, orig->id);
    CHECK(orig != NULL && mcode_store_truncate_turns(orig, 1));
    CHECK_STR(orig->session_id, "codex_sess_1");
    CHECK(!orig->session_fork_pending);
    CHECK_STR(orig->revert_before_turn_id, "turn_2");

    /* Rewinding when the dropped turn lacks provider_turn_id falls back to clearing session_id */
    mcode_thread *noid = mcode_store_add_thread(&s, p, "Legacy Codex", APP_AGENT_CODEX,
                                                "gpt-5.4", false, "/tmp/codex-fork", "main");
    snprintf(noid->session_id, sizeof noid->session_id, "codex_old");
    (void)mcode_thread_add_turn(noid, "Turn A");
    (void)mcode_thread_add_turn(noid, "Turn B");
    CHECK(mcode_store_truncate_turns(noid, 1));
    CHECK_STR(noid->session_id, "");
    CHECK_STR(noid->revert_before_turn_id, "");

    /* Persist & reload v2 fields */
    char orig_id[MCODE_ID_MAX], pf_id[MCODE_ID_MAX];
    snprintf(orig_id, sizeof orig_id, "%s", orig->id);
    snprintf(pf_id, sizeof pf_id, "%s", pf->id);
    CHECK(mcode_store_save(&s, v2_path));

    mcode_store s2;
    mcode_store_init(&s2);
    CHECK(mcode_store_load(&s2, v2_path));
    mcode_thread *orig2 = mcode_store_find_or_load_thread(&s2, orig_id);
    mcode_thread *pf2 = mcode_store_find_or_load_thread(&s2, pf_id);
    CHECK(orig2 != NULL && pf2 != NULL);
    if (orig2) {
        CHECK_STR(orig2->session_id, "codex_sess_1");
        CHECK_STR(orig2->revert_before_turn_id, "turn_2");
        CHECK(mcode_store_ensure_turns_loaded(&s2, orig2));
        CHECK(orig2->turn_count == 1);
        CHECK_STR(orig2->turns[0].provider_turn_id, "turn_1");
    }
    if (pf2) {
        CHECK_STR(pf2->session_id, "codex_sess_1");
        CHECK(pf2->session_fork_pending);
        CHECK_STR(pf2->fork_last_turn_id, "turn_1");
    }

    mcode_store_free(&s2);
    mcode_store_free(&s);

    /* 3. Any user_version (e.g. 99) + extra unknown columns must load, save, and preserve columns */
    {
        sqlite3 *fdb = NULL;
        CHECK(sqlite3_open(v2_path, &fdb) == SQLITE_OK && fdb != NULL);
        if (fdb) {
            CHECK(sqlite3_exec(fdb,
                               "ALTER TABLE threads ADD COLUMN comparison_json TEXT;"
                               "UPDATE threads SET comparison_json = '{\"kept\":1}';"
                               "PRAGMA user_version = 99;",
                               NULL, NULL, NULL) == SQLITE_OK);
            sqlite3_close(fdb);
        }
        mcode_store sf;
        mcode_store_init(&sf);
        CHECK(mcode_store_load(&sf, v2_path));
        mcode_thread *ot = mcode_store_find_or_load_thread(&sf, orig_id);
        CHECK(ot != NULL);
        if (ot) snprintf(ot->title, sizeof ot->title, "Updated Future");
        CHECK(mcode_store_save(&sf, v2_path));
        mcode_store_free(&sf);

        CHECK(sqlite3_open(v2_path, &fdb) == SQLITE_OK && fdb != NULL);
        if (fdb) {
            sqlite3_stmt *st = NULL;
            CHECK(sqlite3_prepare_v2(fdb, "SELECT title, comparison_json FROM threads WHERE id = ?1;",
                                     -1, &st, NULL) == SQLITE_OK);
            sqlite3_bind_text(st, 1, orig_id, -1, SQLITE_STATIC);
            CHECK(sqlite3_step(st) == SQLITE_ROW);
            CHECK_STR((const char *)sqlite3_column_text(st, 0), "Updated Future");
            CHECK_STR((const char *)sqlite3_column_text(st, 1), "{\"kept\":1}");
            sqlite3_finalize(st);
            sqlite3_close(fdb);
        }
    }
}

#ifndef _WIN32
static void poll_agent_run_to_completion(mcode_agent_run *run, mcode_thread *thr) {
    bool finished = false;
    for (int w = 0; w < 300 && !finished; ++w) {
        usleep(10000);
        mcode_agent_poll(run, thr, NULL, NULL, &finished);
    }
    CHECK(finished);
    mcode_agent_destroy(run);
}

static void read_small_file(const char *path, char *buf, size_t cap) {
    buf[0] = '\0';
    FILE *f = fopen(path, "rb");
    if (!f) return;
    size_t nr = fread(buf, 1, cap - 1, f);
    buf[nr] = '\0';
    fclose(f);
}

static void test_live_claude_codex_agy_session_flows(void) {
    char tmp_dir[MCODE_PATH_MAX];
    make_temp_dir(tmp_dir, sizeof tmp_dir, "live-sess");

    char mcp_file[MCODE_PATH_MAX];
    snprintf(mcp_file, sizeof mcp_file, "%s/mcp.json", tmp_dir);
    FILE *f = fopen(mcp_file, "wb");
    CHECK(f != NULL);
    if (f) {
        fprintf(f,
            "{\"mcpServers\":{"
            "\"fs_tools\":{\"command\":\"npx\",\"args\":[\"-y\",\"server-fs\"]},"
            "\"remote.api\":{\"url\":\"https://mcp.example.com/v1\",\"headers\":{\"X-Tok\":\"k1\"}}"
            "}}\n");
        fclose(f);
    }

    /* 1. Mock Claude script: logs argv + first stdin line, emits init session + result */
    char mock_claude[MCODE_PATH_MAX], claude_args[MCODE_PATH_MAX], claude_in[MCODE_PATH_MAX];
    snprintf(mock_claude, sizeof mock_claude, "%s/mock-claude.sh", tmp_dir);
    snprintf(claude_args, sizeof claude_args, "%s/claude.args", tmp_dir);
    snprintf(claude_in, sizeof claude_in, "%s/claude.stdin", tmp_dir);
    f = fopen(mock_claude, "wb");
    CHECK(f != NULL);
    if (f) {
        fprintf(f,
            "#!/bin/sh\n"
            "printf '%%s\\n' \"$@\" > '%s'\n"
            "IFS= read -r line\n"
            "printf '%%s\\n' \"$line\" > '%s'\n"
            "printf '{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"claude_new_42\"}\\n'\n"
            "printf '{\"type\":\"result\",\"subtype\":\"success\",\"result\":\"Done\",\"is_error\":false}\\n'\n",
            claude_args, claude_in);
        fclose(f);
        (void)chmod(mock_claude, 0755);
    }

    app_settings st;
    memset(&st, 0, sizeof st);
    snprintf(st.mcode.claude_bin, sizeof st.mcode.claude_bin, "%s", mock_claude);
    snprintf(st.mcode.mcp_config_path, sizeof st.mcode.mcp_config_path, "%s", mcp_file);

    /* 1a. Claude prior-context replay after rewind/partial fork (empty session_id, existing turns) */
    {
        mcode_thread t;
        memset(&t, 0, sizeof t);
        t.agent = APP_AGENT_CLAUDE;
        snprintf(t.workdir, sizeof t.workdir, "%s", tmp_dir);
        mcode_turn *prev = mcode_thread_add_turn(&t, "Audit token.c");
        mcode_block *pb = mcode_turn_add_block(prev, MCODE_BLOCK_TEXT);
        mcode_str_set(&pb->text, "Found nil deref in parse_jwt()");

        char err[128] = "";
        mcode_agent_run *run = mcode_agent_start_ex(&t, &st, NULL, NULL,
                                                    "Patch parse_jwt now", NULL, 0,
                                                    err, sizeof err);
        CHECK(run != NULL);
        if (run) poll_agent_run_to_completion(run, &t);

        char stdin_buf[8192];
        read_small_file(claude_in, stdin_buf, sizeof stdin_buf);
        CHECK(strstr(stdin_buf, "[Prior Conversation Context]") != NULL);
        CHECK(strstr(stdin_buf, "Audit token.c") != NULL);
        CHECK(strstr(stdin_buf, "Found nil deref in parse_jwt()") != NULL);
        CHECK(strstr(stdin_buf, "Patch parse_jwt now") != NULL);
        CHECK_STR(t.session_id, "claude_new_42");
        mcode_thread_free(&t);
    }

    /* 1b. Claude native --fork-session clears session_fork_pending and avoids prior-ctx duplication */
    {
        mcode_thread t;
        memset(&t, 0, sizeof t);
        t.agent = APP_AGENT_CLAUDE;
        snprintf(t.workdir, sizeof t.workdir, "%s", tmp_dir);
        snprintf(t.session_id, sizeof t.session_id, "claude_orig_1");
        t.session_fork_pending = true;
        (void)mcode_thread_add_turn(&t, "Prior question");

        char err[128] = "";
        mcode_agent_run *run = mcode_agent_start_ex(&t, &st, NULL, NULL,
                                                    "Explore alternative", NULL, 0,
                                                    err, sizeof err);
        CHECK(run != NULL);
        if (run) poll_agent_run_to_completion(run, &t);

        char args_buf[4096], stdin_buf[4096];
        read_small_file(claude_args, args_buf, sizeof args_buf);
        read_small_file(claude_in, stdin_buf, sizeof stdin_buf);
        CHECK(strstr(args_buf, "--resume\nclaude_orig_1\n") != NULL);
        CHECK(strstr(args_buf, "--fork-session\n") != NULL);
        CHECK(strstr(stdin_buf, "[Prior Conversation Context]") == NULL);
        CHECK(strstr(stdin_buf, "Explore alternative") != NULL);
        CHECK_STR(t.session_id, "claude_new_42");
        CHECK(!t.session_fork_pending);
        mcode_thread_free(&t);
    }

    /* 2. Mock Codex app-server: tests -c mcp_servers.*, thread/fork, thread/revert, and error fallback */
    char mock_codex[MCODE_PATH_MAX], codex_args[MCODE_PATH_MAX], codex_rpc[MCODE_PATH_MAX];
    snprintf(mock_codex, sizeof mock_codex, "%s/mock-codex-rpc.sh", tmp_dir);
    snprintf(codex_args, sizeof codex_args, "%s/codex-rpc.args", tmp_dir);
    snprintf(codex_rpc, sizeof codex_rpc, "%s/codex-rpc.log", tmp_dir);
    f = fopen(mock_codex, "wb");
    CHECK(f != NULL);
    if (f) {
        fprintf(f,
            "#!/bin/sh\n"
            "printf '%%s\\n' \"$@\" > '%s'\n"
            ": > '%s'\n"
            "while IFS= read -r line; do\n"
            "  printf '%%s\\n' \"$line\" >> '%s'\n"
            "  case \"$line\" in\n"
            "    *'\"method\":\"initialize\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"userAgent\":\"mock\"}}\\n'\n"
            "      ;;\n"
            "    *'\"method\":\"thread/fork\"'*'\"threadId\":\"fail_fork\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":2,\"error\":{\"code\":-1,\"message\":\"rollout missing\"}}\\n'\n"
            "      ;;\n"
            "    *'\"method\":\"thread/fork\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"thread\":{\"id\":\"codex_forked_9\"}}}\\n'\n"
            "      ;;\n"
            "    *'\"method\":\"thread/resume\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"thread\":{\"id\":\"codex_resumed_7\"}}}\\n'\n"
            "      ;;\n"
            "    *'\"method\":\"thread/revert\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":25,\"result\":{}}\\n'\n"
            "      ;;\n"
            "    *'\"method\":\"thread/start\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":20,\"result\":{\"thread\":{\"id\":\"codex_fresh_1\"}}}\\n'\n"
            "      ;;\n"
            "    *'\"method\":\"turn/start\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{\"turn\":{\"id\":\"turn_live_1\"}}}\\n'\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"turn/started\",\"params\":{\"turn\":{\"id\":\"turn_live_1\"}}}\\n'\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"item/agentMessage/delta\",\"params\":{\"delta\":\"ok\"}}\\n'\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"turn/completed\",\"params\":{\"turn\":{\"status\":\"completed\"}}}\\n'\n"
            "      exit 0\n"
            "      ;;\n"
            "  esac\n"
            "done\n",
            codex_args, codex_rpc, codex_rpc);
        fclose(f);
        (void)chmod(mock_codex, 0755);
    }
    snprintf(st.mcode.codex_bin, sizeof st.mcode.codex_bin, "%s", mock_codex);

    /* 2a. Codex partial fork + MCP -c overrides + provider_turn_id capture */
    {
        mcode_thread t;
        memset(&t, 0, sizeof t);
        t.agent = APP_AGENT_CODEX;
        snprintf(t.workdir, sizeof t.workdir, "%s", tmp_dir);
        snprintf(t.session_id, sizeof t.session_id, "codex_orig_1");
        t.session_fork_pending = true;
        snprintf(t.fork_last_turn_id, sizeof t.fork_last_turn_id, "turn_1");
        (void)mcode_thread_add_turn(&t, "Prior turn");

        char err[128] = "";
        mcode_agent_run *run = mcode_agent_start_ex(&t, &st, NULL, NULL,
                                                    "Branch from turn 1", NULL, 0,
                                                    err, sizeof err);
        CHECK(run != NULL);
        if (run) poll_agent_run_to_completion(run, &t);

        char args_buf[4096], rpc_buf[8192];
        read_small_file(codex_args, args_buf, sizeof args_buf);
        read_small_file(codex_rpc, rpc_buf, sizeof rpc_buf);
        CHECK(strstr(args_buf, "mcp_servers.fs_tools={command=\"npx\"") != NULL);
        CHECK(strstr(args_buf, "mcp_servers.remote_api={url=\"https://mcp.example.com/v1\"") != NULL);
        CHECK(strstr(rpc_buf, "\"method\":\"thread/fork\"") != NULL);
        CHECK(strstr(rpc_buf, "\"lastTurnId\":\"turn_1\"") != NULL);
        CHECK_STR(t.session_id, "codex_forked_9");
        CHECK(!t.session_fork_pending);
        CHECK_STR(t.fork_last_turn_id, "");
        CHECK(t.turn_count == 2);
        CHECK_STR(t.turns[1].provider_turn_id, "turn_live_1");
        mcode_thread_free(&t);
    }

    /* 2b. Codex native thread/revert after rewind */
    {
        mcode_thread t;
        memset(&t, 0, sizeof t);
        t.agent = APP_AGENT_CODEX;
        snprintf(t.workdir, sizeof t.workdir, "%s", tmp_dir);
        snprintf(t.session_id, sizeof t.session_id, "codex_resumed_7");
        snprintf(t.revert_before_turn_id, sizeof t.revert_before_turn_id, "turn_2");
        (void)mcode_thread_add_turn(&t, "Kept turn");

        char err[128] = "";
        mcode_agent_run *run = mcode_agent_start_ex(&t, &st, NULL, NULL,
                                                    "Retry turn 2", NULL, 0,
                                                    err, sizeof err);
        CHECK(run != NULL);
        if (run) poll_agent_run_to_completion(run, &t);

        char rpc_buf[8192];
        read_small_file(codex_rpc, rpc_buf, sizeof rpc_buf);
        CHECK(strstr(rpc_buf, "\"method\":\"thread/resume\"") != NULL);
        CHECK(strstr(rpc_buf, "\"method\":\"thread/revert\"") != NULL);
        CHECK(strstr(rpc_buf, "\"beforeTurnId\":\"turn_2\"") != NULL);
        CHECK_STR(t.revert_before_turn_id, "");
        mcode_thread_free(&t);
    }

    /* 2c. Codex thread/fork RPC error falls back to fresh thread/start with prior context */
    {
        mcode_thread t;
        memset(&t, 0, sizeof t);
        t.agent = APP_AGENT_CODEX;
        snprintf(t.workdir, sizeof t.workdir, "%s", tmp_dir);
        snprintf(t.session_id, sizeof t.session_id, "fail_fork");
        t.session_fork_pending = true;
        mcode_turn *prev = mcode_thread_add_turn(&t, "Earlier Codex question");
        mcode_block *pb = mcode_turn_add_block(prev, MCODE_BLOCK_TEXT);
        mcode_str_set(&pb->text, "Earlier Codex answer");

        char err[128] = "";
        mcode_agent_run *run = mcode_agent_start_ex(&t, &st, NULL, NULL,
                                                    "Continue after fallback", NULL, 0,
                                                    err, sizeof err);
        CHECK(run != NULL);
        if (run) poll_agent_run_to_completion(run, &t);

        char rpc_buf[8192];
        read_small_file(codex_rpc, rpc_buf, sizeof rpc_buf);
        CHECK(strstr(rpc_buf, "\"method\":\"thread/fork\"") != NULL);
        CHECK(strstr(rpc_buf, "\"method\":\"thread/start\"") != NULL);
        CHECK(strstr(rpc_buf, "[Prior Conversation Context]") != NULL);
        CHECK(strstr(rpc_buf, "Earlier Codex question") != NULL);
        CHECK_STR(t.session_id, "codex_fresh_1");
        CHECK(!t.session_fork_pending);
        mcode_thread_free(&t);
    }

    /* 3. Mock Antigravity ACP: verifies mcpServers array populated in session/new */
    char mock_agy[MCODE_PATH_MAX], agy_rpc[MCODE_PATH_MAX];
    snprintf(mock_agy, sizeof mock_agy, "%s/mock-agy-acp.sh", tmp_dir);
    snprintf(agy_rpc, sizeof agy_rpc, "%s/agy-acp.log", tmp_dir);
    f = fopen(mock_agy, "wb");
    CHECK(f != NULL);
    if (f) {
        fprintf(f,
            "#!/bin/sh\n"
            ": > '%s'\n"
            "while IFS= read -r line; do\n"
            "  printf '%%s\\n' \"$line\" >> '%s'\n"
            "  case \"$line\" in\n"
            "    *'\"method\":\"initialize\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"protocolVersion\":1}}\\n'\n"
            "      ;;\n"
            "    *'\"method\":\"session/new\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"sessionId\":\"agy_s1\"}}\\n'\n"
            "      ;;\n"
            "    *'\"method\":\"session/set_model\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":4,\"error\":{\"message\":\"Unknown model\"}}\\n'\n"
            "      ;;\n"
            "    *'\"method\":\"session/prompt\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":{\"stopReason\":\"end_turn\"}}\\n'\n"
            "      exit 0\n"
            "      ;;\n"
            "  esac\n"
            "done\n",
            agy_rpc, agy_rpc);
        fclose(f);
        (void)chmod(mock_agy, 0755);
    }
    snprintf(st.mcode.agy_bin, sizeof st.mcode.agy_bin, "%s", mock_agy);
    for (int reject_model = 0; reject_model < 2; ++reject_model) {
        mcode_thread t;
        memset(&t, 0, sizeof t);
        t.agent = APP_AGENT_AGY;
        snprintf(t.workdir, sizeof t.workdir, "%s", tmp_dir);
        if (reject_model) snprintf(t.model, sizeof t.model, "unknown-model");

        char err[128] = "";
        mcode_agent_run *run = mcode_agent_start_ex(&t, &st, NULL, NULL,
                                                    "Ping ACP MCP", NULL, 0,
                                                    err, sizeof err);
        CHECK(run != NULL);
        if (run) poll_agent_run_to_completion(run, &t);

        char rpc_buf[8192];
        read_small_file(agy_rpc, rpc_buf, sizeof rpc_buf);
        CHECK(strstr(rpc_buf, "\"method\":\"session/new\"") != NULL);
        CHECK(strstr(rpc_buf, "\"name\":\"fs_tools\"") != NULL);
        CHECK(strstr(rpc_buf, "\"command\":\"npx\"") != NULL);
        CHECK(strstr(rpc_buf, "\"name\":\"remote.api\"") != NULL);
        CHECK(strstr(rpc_buf, "\"type\":\"http\"") != NULL);
        CHECK_STR(t.session_id, "agy_s1");
        CHECK((strstr(rpc_buf, "\"method\":\"session/prompt\"") != NULL) == !reject_model);
        CHECK(t.turn_count == 1 && t.turns[0].failed == (bool)reject_model);
        mcode_thread_free(&t);
    }
}
#endif

typedef struct {
    mcode_mutex mu;
    int hits;
} fs_watch_test_ctx;

static void on_fs_watch_test_hit(void *user) {
    fs_watch_test_ctx *c = (fs_watch_test_ctx *)user;
    mcode_mutex_lock(&c->mu);
    c->hits++;
    mcode_mutex_unlock(&c->mu);
}

static void test_search_replace_large_files_and_fs_watch(void) {
    /* 1. Glob matching & include/exclude filtering */
    CHECK(mcode_glob_match("*.c", "main.c"));
    CHECK(mcode_glob_match("*.c", "src/sub/main.c"));
    CHECK(!mcode_glob_match("*.c", "src/sub/main.h"));
    CHECK(mcode_glob_match("src/**/*.c", "src/a.c"));
    CHECK(mcode_glob_match("src/**/*.c", "src/deep/nested/b.c"));
    CHECK(!mcode_glob_match("src/**/*.c", "tests/a.c"));
    CHECK(mcode_glob_match("src/", "src/foo/bar.h"));
    CHECK(mcode_glob_match("a?c.txt", "abc.txt"));
    CHECK(!mcode_glob_match("a?c.txt", "a/c.txt"));

    CHECK(mcode_path_matches_globs("src/app.c", "*.c, *.h", "tests/*"));
    CHECK(!mcode_path_matches_globs("tests/app.c", "*.c, *.h", "tests/*"));
    CHECK(!mcode_path_matches_globs("src/app_gen.c", "*.c, !*_gen.c", ""));
    CHECK(mcode_path_matches_globs("src/app.c", "*.c, !*_gen.c", ""));

    /* 2. Regex search, glob filters, invalid regex error, and regex capture replace */
    char dir[MCODE_PATH_MAX];
    make_temp_dir(dir, sizeof dir, "sr-large");
    char err[192] = "";
    const char *alpha_src = "int fn_foo(42);\nint fn_bar(99);\n// old_token\n";
    const char *beta_src = "int fn_hdr(7);\n";
    const char *tst_src = "int fn_tst(1);\n";
    CHECK(mcode_file_write(dir, "src/alpha.c", alpha_src, strlen(alpha_src), err, sizeof err));
    CHECK(mcode_file_write(dir, "src/beta.h", beta_src, strlen(beta_src), err, sizeof err));
    CHECK(mcode_file_write(dir, "tests/alpha_test.c", tst_src, strlen(tst_src), err, sizeof err));
    /* Binary file should be skipped by replace */
    {
        char bin_path[MCODE_PATH_MAX + 32];
        snprintf(bin_path, sizeof bin_path, "%s/src/blob.bin", dir);
        FILE *bf = fopen(bin_path, "wb");
        CHECK(bf != NULL);
        if (bf) {
            const unsigned char raw[] = { 'f', 'n', '_', 'z', '(', '1', ')', '\0', 0xFF, 0x01 };
            fwrite(raw, 1, sizeof raw, bf);
            fclose(bf);
        }
    }

    mcode_search_hit hits[32];
    mcode_search_opts opts = {
        .case_sensitive = true,
        .use_regex = true,
        .include_glob = "src/**",
        .exclude_glob = "*.h, *.bin",
    };
    int nh = mcode_project_search_text_ex(dir, false, "fn_([a-z]+)\\(([0-9]+)\\)", &opts,
                                          hits, 32, err, sizeof err);
    CHECK(nh == 2);
    CHECK_STR(err, "");
    if (nh == 2) {
        CHECK_STR(hits[0].rel_path, "src/alpha.c");
        CHECK(hits[0].line == 1);
        CHECK_STR(hits[1].rel_path, "src/alpha.c");
        CHECK(hits[1].line == 2);
    }

    int bad = mcode_project_search_text_ex(dir, false, "[unclosed", &opts,
                                           hits, 32, err, sizeof err);
    CHECK(bad == -1);
    CHECK(err[0] != '\0');

    mcode_replace_result rres;
    CHECK(mcode_project_replace_text(dir, false, "fn_([a-z]+)\\(([0-9]+)\\)",
                                     "call_$1(arg=$2, $$1)", &opts,
                                     &rres, err, sizeof err));
    CHECK(rres.files_changed == 1);
    CHECK(rres.replacements == 2);

    char *buf = NULL;
    size_t cap = 0;
    bool is_bin = false, trunc = false;
    int64_t fsz = 0;
    CHECK(mcode_file_read_preview(dir, "src/alpha.c", &buf, &cap, &is_bin, &trunc, &fsz));
    CHECK(buf != NULL && strstr(buf, "call_foo(arg=42, $1)") != NULL);
    CHECK(buf != NULL && strstr(buf, "call_bar(arg=99, $1)") != NULL);
    free(buf);
    /* Excluded header and tests file must remain untouched */
    CHECK(mcode_file_read_preview(dir, "src/beta.h", &buf, &cap, &is_bin, &trunc, &fsz));
    CHECK(buf != NULL && strstr(buf, "fn_hdr(7)") != NULL);
    free(buf);
    CHECK(mcode_file_read_preview(dir, "tests/alpha_test.c", &buf, &cap, &is_bin, &trunc, &fsz));
    CHECK(buf != NULL && strstr(buf, "fn_tst(1)") != NULL);
    free(buf);

    /* Literal case-insensitive replace */
    mcode_search_opts lit_opts = { .case_sensitive = false, .use_regex = false };
    CHECK(mcode_project_replace_text(dir, false, "OLD_TOKEN", "NEW_TOKEN", &lit_opts,
                                     &rres, err, sizeof err));
    CHECK(rres.files_changed == 1 && rres.replacements == 1);
    CHECK(mcode_file_read_preview(dir, "src/alpha.c", &buf, &cap, &is_bin, &trunc, &fsz));
    CHECK(buf != NULL && strstr(buf, "NEW_TOKEN") != NULL);
    free(buf);

    /* 3. Large file limits: 700 KB opens editable by default; 4.2 MB truncates at 4 MB then loads full */
    {
        size_t sz700 = 700u * 1024u;
        char *big700 = malloc(sz700 + 1);
        CHECK(big700 != NULL);
        if (big700) {
            memset(big700, 'a', sz700);
            for (size_t k = 79; k < sz700; k += 80) big700[k] = '\n';
            memcpy(big700 + sz700 - 12, "END_700K_OK\n", 12);
            big700[sz700] = '\0';
            CHECK(mcode_file_write(dir, "big700.txt", big700, sz700, err, sizeof err));
            free(big700);

            CHECK(mcode_file_read_preview(dir, "big700.txt", &buf, &cap, &is_bin, &trunc, &fsz));
            CHECK(!is_bin && !trunc && fsz == (int64_t)sz700);
            CHECK(buf != NULL && strstr(buf + sz700 - 32, "END_700K_OK") != NULL);
            free(buf);
        }

        size_t sz42 = (size_t)MCODE_FS_DEFAULT_MAX_BYTES + 128u * 1024u;
        char *big42 = malloc(sz42 + 1);
        CHECK(big42 != NULL);
        if (big42) {
            memset(big42, 'b', sz42);
            for (size_t k = 79; k < sz42; k += 80) big42[k] = '\n';
            memcpy(big42 + sz42 - 12, "END_42MB_OK\n", 12);
            big42[sz42] = '\0';
            CHECK(mcode_file_write(dir, "big42.txt", big42, sz42, err, sizeof err));
            free(big42);

            CHECK(mcode_file_read_preview(dir, "big42.txt", &buf, &cap, &is_bin, &trunc, &fsz));
            CHECK(!is_bin && trunc && fsz == (int64_t)sz42);
            free(buf);

            CHECK(mcode_file_read_preview_ex(dir, "big42.txt", MCODE_FS_FULL_MAX_BYTES,
                                             &buf, &cap, &is_bin, &trunc, &fsz));
            CHECK(!is_bin && !trunc && fsz == (int64_t)sz42);
            CHECK(buf != NULL && strstr(buf + sz42 - 32, "END_42MB_OK") != NULL);
            free(buf);
        }
    }

    /* 4. Live OS filesystem watcher filter & real event notification */
    CHECK(app_fs_watch_path_is_relevant("src/main.c"));
    CHECK(app_fs_watch_path_is_relevant(".git/HEAD"));
    CHECK(app_fs_watch_path_is_relevant(".git/index"));
    CHECK(app_fs_watch_path_is_relevant(".git/refs/heads/main"));
    CHECK(!app_fs_watch_path_is_relevant(".git/index.lock"));
    CHECK(!app_fs_watch_path_is_relevant(".git/objects/ab/123456"));
    CHECK(!app_fs_watch_path_is_relevant(".git/logs/HEAD"));
    CHECK(!app_fs_watch_path_is_relevant("node_modules/foo/index.js"));
    CHECK(!app_fs_watch_path_is_relevant("build/CMakeCache.txt"));
    CHECK(!app_fs_watch_path_is_relevant("src/main.c.mcode.a1b2c3"));

    fs_watch_test_ctx wctx;
    memset(&wctx, 0, sizeof wctx);
    mcode_mutex_init(&wctx.mu);
    app_fs_watch *w = app_fs_watch_start(dir, on_fs_watch_test_hit, &wctx);
    CHECK(w != NULL);
    if (w) {
#ifdef _WIN32
        Sleep(100);
#else
        usleep(100000);
#endif
        CHECK(mcode_file_write(dir, "src/live_watched.c", "int live = 1;\n", 14, err, sizeof err));
        int got_hits = 0;
        for (int i = 0; i < 150; ++i) {
            mcode_mutex_lock(&wctx.mu);
            got_hits = wctx.hits;
            mcode_mutex_unlock(&wctx.mu);
            if (got_hits > 0) break;
#ifdef _WIN32
            Sleep(20);
#else
            usleep(20000);
#endif
        }
        CHECK(got_hits > 0);
        app_fs_watch_stop(w);
    }
    mcode_mutex_destroy(&wctx.mu);
}

#ifndef _WIN32
typedef struct {
    mcode_proc *proc;
    bool write_returned;
    bool write_ok;
} blocked_write_ctx;

static void *blocked_write_thread(void *arg) {
    blocked_write_ctx *ctx = (blocked_write_ctx *)arg;
    char *big = malloc(2u * 1024u * 1024u);
    if (big) {
        memset(big, 'A', 2u * 1024u * 1024u);
        ctx->write_ok = mcode_proc_write(ctx->proc, big, 2u * 1024u * 1024u);
        free(big);
    }
    ctx->write_returned = true;
    return NULL;
}
#endif

static void test_audit_bugfix_regressions(void) {
    /* 1. SSRF / private network URL blocking in app_http_download_file */
    {
        char tmp_dir[MCODE_PATH_MAX], dst[MCODE_PATH_MAX];
        make_temp_dir(tmp_dir, sizeof tmp_dir, "ssrf");
        snprintf(dst, sizeof dst, "%s/out.bin", tmp_dir);
        static const char *const k_blocked[] = {
            "http://127.0.0.1:9/a.png",
            "http://localhost/a.png",
            "http://169.254.169.254/latest/meta-data/",
            "http://[::1]/a.png",
            "http://10.0.0.1/a.png",
            "http://192.168.1.1/a.png",
            "http://0x7f000001/a.png",
            "file:///etc/hosts",
        };
        for (size_t i = 0; i < sizeof(k_blocked) / sizeof(k_blocked[0]); ++i) {
            CHECK(!app_http_download_file(k_blocked[i], dst, 65536, NULL, NULL));
        }
    }

    /* 2. Store aliasing on remove + switch DB path preserving unloaded turns + read-only DB */
    {
        char dir[MCODE_PATH_MAX], db1[MCODE_PATH_MAX], db2[MCODE_PATH_MAX];
        make_temp_dir(dir, sizeof dir, "store-reg");
        snprintf(db1, sizeof db1, "%s/a.db", dir);
        snprintf(db2, sizeof db2, "%s/b.db", dir);

        mcode_store s;
        mcode_store_init(&s);
        mcode_project *p = mcode_store_add_project(&s, dir, "RegProj");
        CHECK(p != NULL);
        mcode_thread *t1 = mcode_store_add_thread(&s, p, "T1", APP_AGENT_CLAUDE, "", false, dir, "main");
        mcode_thread *t2 = mcode_store_add_thread(&s, p, "T2", APP_AGENT_CODEX, "", false, dir, "main");
        CHECK(t1 != NULL && t2 != NULL);
        if (t1 && t2) {
            mcode_turn *u1 = mcode_thread_add_turn(t1, "Hello T1");
            mcode_block *b1 = mcode_turn_add_block(u1, MCODE_BLOCK_TEXT);
            mcode_str_set(&b1->text, "Reply T1");
            mcode_turn *u2 = mcode_thread_add_turn(t2, "Hello T2");
            mcode_block *b2 = mcode_turn_add_block(u2, MCODE_BLOCK_TEXT);
            mcode_str_set(&b2->text, "Reply T2");
            snprintf(s.selected_thread_id, sizeof s.selected_thread_id, "%s", t1->id);
            CHECK(mcode_store_save(&s, db1));

            /* Remove using aliased pointer into threads array */
            char t1_id[MCODE_ID_MAX], t2_id[MCODE_ID_MAX];
            snprintf(t1_id, sizeof t1_id, "%s", t1->id);
            snprintf(t2_id, sizeof t2_id, "%s", t2->id);
            mcode_store_free(&s);

            /* Reload lazily: only t1 turns are hydrated initially; saving to db2 must keep t2's turns */
            mcode_store_init(&s);
            CHECK(mcode_store_load(&s, db1));
            mcode_thread *lt2 = mcode_store_find_thread(&s, t2_id);
            CHECK(lt2 != NULL && !lt2->turns_loaded);
            CHECK(mcode_store_save(&s, db2));
            mcode_store_free(&s);

            mcode_store_init(&s);
            CHECK(mcode_store_load(&s, db2));
            mcode_thread *rt2 = mcode_store_find_or_load_thread(&s, t2_id);
            CHECK(rt2 != NULL);
            if (rt2) {
                CHECK(mcode_store_ensure_turns_loaded(&s, rt2));
                CHECK(rt2->turn_count == 1);
                if (rt2->turn_count == 1) CHECK_STR(mcode_str_cstr(&rt2->turns[0].prompt), "Hello T2");
            }
            /* Test aliasing removal directly */
            mcode_thread *rt1 = mcode_store_find_thread(&s, t1_id);
            CHECK(rt1 != NULL);
            if (rt1) {
                mcode_store_remove_thread(&s, rt1->id);
                CHECK(mcode_store_find_thread(&s, t1_id) == NULL);
            }
            if (s.project_count > 0) {
                char pid_copy[MCODE_ID_MAX];
                snprintf(pid_copy, sizeof pid_copy, "%s", s.projects[0].id);
                mcode_store_remove_project(&s, s.projects[0].id);
                CHECK(mcode_store_find_project(&s, pid_copy) == NULL);
            }
            mcode_store_free(&s);

#ifndef _WIN32
            /* Read-only DB: load hydrates non-selected threads before closing handle */
            CHECK(chmod(db2, 0444) == 0);
            mcode_store_init(&s);
            CHECK(mcode_store_load(&s, db2));
            mcode_thread *rot2 = mcode_store_find_thread(&s, t2_id);
            CHECK(rot2 != NULL && rot2->turns_loaded && rot2->turn_count == 1);
            mcode_store_free(&s);
            (void)chmod(db2, 0644);
#endif
        } else {
            mcode_store_free(&s);
        }
    }

    /* 3. Git unstage on tracked file (must NOT stage deletion) + monorepo subdirectory */
    {
        char repo[MCODE_PATH_MAX], sub[MCODE_PATH_MAX], err[256] = "";
        make_temp_dir(repo, sizeof repo, "git-reg");
        CHECK(mcode_git_init_repo(repo, err, sizeof err));
        const char *cfg_name[] = { "git", "config", "user.name", "Mcode Test", NULL };
        const char *cfg_mail[] = { "git", "config", "user.email", "test@mcode.local", NULL };
        CHECK(run_git_cmd(repo, cfg_name));
        CHECK(run_git_cmd(repo, cfg_mail));
        CHECK(mcode_dir_create(repo, "sub", err, sizeof err));
        CHECK(mcode_file_write(repo, "sub/a.txt", "v1\n", 3, err, sizeof err));

        /* Unborn HEAD unstage must keep working file */
        CHECK(mcode_git_stage_file(repo, "sub/a.txt", err, sizeof err));
        CHECK(mcode_git_unstage_file(repo, "sub/a.txt", err, sizeof err));
        CHECK(mcode_file_stat(repo, "sub/a.txt", NULL, NULL, NULL));

        /* Commit initial file, then modify & stage -> unstage must NOT stage deletion */
        CHECK(mcode_git_commit_all(repo, "init", err, sizeof err));
        CHECK(mcode_file_write(repo, "sub/a.txt", "v2\n", 3, err, sizeof err));
        CHECK(mcode_git_stage_file(repo, "sub/a.txt", err, sizeof err));
        CHECK(mcode_git_unstage_file(repo, "sub/a.txt", err, sizeof err));

        mcode_diff_file *gfiles = NULL;
        int gn = 0;
        CHECK(mcode_git_list_changes(repo, &gfiles, &gn, NULL, NULL));
        CHECK(gn == 1);
        if (gn == 1 && gfiles) {
            CHECK_STR(gfiles[0].path, "sub/a.txt");
            CHECK(!gfiles[0].staged);
            CHECK(strcmp(gfiles[0].status, "D") != 0);
        }
        free(gfiles);
        gfiles = NULL;

        /* Monorepo subdirectory operations handle repo-root-relative paths returned by git status */
        snprintf(sub, sizeof sub, "%s/sub", repo);
        CHECK(mcode_git_list_changes(sub, &gfiles, &gn, NULL, NULL));
        CHECK(gn == 1);
        if (gn == 1 && gfiles) {
            CHECK_STR(gfiles[0].path, "sub/a.txt");
            CHECK(!gfiles[0].staged);
            char *old_s = NULL, *new_s = NULL;
            CHECK(mcode_git_load_file_diff(sub, &gfiles[0], &old_s, &new_s));
            if (old_s && new_s) {
                CHECK(strstr(old_s, "v1") != NULL && strstr(new_s, "v2") != NULL);
            }
            free(old_s);
            free(new_s);
            CHECK(mcode_git_stage_file(sub, gfiles[0].path, err, sizeof err));
        }
        free(gfiles);
        gfiles = NULL;

        CHECK(mcode_git_list_changes(sub, &gfiles, &gn, NULL, NULL));
        CHECK(gn == 1 && gfiles && gfiles[0].staged);
        if (gn == 1 && gfiles) {
            CHECK(mcode_git_unstage_file(sub, gfiles[0].path, err, sizeof err));
        }
        free(gfiles);
        gfiles = NULL;
        CHECK(mcode_git_list_changes(sub, &gfiles, &gn, NULL, NULL));
        CHECK(gn == 1 && gfiles && !gfiles[0].staged);
        free(gfiles);
        gfiles = NULL;

        /* Untracked files inside a git repo must be found by both project search and replace */
        CHECK(mcode_file_write(repo, "sub/untracked_sr.c", "int ut_tok_1 = 1;\n", 18, err, sizeof err));
        mcode_search_hit uhits[8];
        mcode_search_opts uopts = { .case_sensitive = true, .use_regex = true, .include_glob = "sub/**" };
        CHECK(mcode_project_search_text_ex(repo, true, "ut_tok_([0-9]+)", &uopts, uhits, 8, err, sizeof err) == 1);
        mcode_replace_result urres;
        CHECK(mcode_project_replace_text(repo, true, "ut_tok_([0-9]+)", "ut_new_$1", &uopts, &urres, err, sizeof err));
        CHECK(urres.files_changed == 1 && urres.replacements == 1);

        /* Checkpoint capture/restore must preserve LF bytes and keep clean files clean under core.autocrlf=true */
        {
            CHECK(mcode_file_delete(repo, "sub/untracked_sr.c", err, sizeof err));
            CHECK(mcode_git_commit_all(repo, "clean base", err, sizeof err));
            const char *cfg_ac[] = { "git", "config", "core.autocrlf", "true", NULL };
            CHECK(run_git_cmd(repo, cfg_ac));
            char ckpt[64] = "";
            CHECK(mcode_git_capture_tree(repo, ckpt, sizeof ckpt));
            CHECK(mcode_file_write(repo, "sub/a.txt", "mutated\n", 8, err, sizeof err));
            CHECK(mcode_git_restore_tree(repo, ckpt, err, sizeof err));
            check_file_eq(repo, "sub/a.txt", "v2\n");
            CHECK(mcode_git_list_changes(repo, &gfiles, &gn, NULL, NULL));
            CHECK(gn == 0);
            free(gfiles);
            gfiles = NULL;
        }
    }

#ifndef _WIN32
    /* 4. Symlink escape containment in mcode_files & mcode_git_discard_file */
    {
        char out_dir[MCODE_PATH_MAX], repo_dir[MCODE_PATH_MAX], secret[MCODE_PATH_MAX];
        char link_dir[MCODE_PATH_MAX], link_file[MCODE_PATH_MAX], dangling[MCODE_PATH_MAX];
        char err[256] = "";
        make_temp_dir(out_dir, sizeof out_dir, "sym-out");
        make_temp_dir(repo_dir, sizeof repo_dir, "sym-repo");
        CHECK(mcode_git_init_repo(repo_dir, err, sizeof err));
        CHECK(mcode_file_write(out_dir, "secret.txt", "TOP_SECRET\n", 11, err, sizeof err));
        snprintf(secret, sizeof secret, "%s/secret.txt", out_dir);
        snprintf(link_dir, sizeof link_dir, "%s/ext_dir", repo_dir);
        snprintf(link_file, sizeof link_file, "%s/ext_file.txt", repo_dir);
        snprintf(dangling, sizeof dangling, "%s/dangling.txt", repo_dir);
        CHECK(symlink(out_dir, link_dir) == 0);
        CHECK(symlink(secret, link_file) == 0);
        char dang_target[MCODE_PATH_MAX];
        snprintf(dang_target, sizeof dang_target, "%s/should_not_exist.txt", out_dir);
        CHECK(symlink(dang_target, dangling) == 0);

        char *buf = NULL;
        size_t cap = 0;
        bool is_bin = false, trunc = false;
        int64_t fsz = 0;
        CHECK(!mcode_file_read_preview(repo_dir, "ext_dir/secret.txt", &buf, &cap, &is_bin, &trunc, &fsz));
        CHECK(!mcode_file_read_preview(repo_dir, "ext_file.txt", &buf, &cap, &is_bin, &trunc, &fsz));
        CHECK(!mcode_file_write(repo_dir, "ext_dir/secret.txt", "hacked", 6, err, sizeof err));
        CHECK(!mcode_file_write(repo_dir, "ext_file.txt", "hacked", 6, err, sizeof err));
        CHECK(!mcode_file_write(repo_dir, "dangling.txt", "hacked", 6, err, sizeof err));
        CHECK(!mcode_file_create(repo_dir, "ext_dir/new.txt", err, sizeof err));
        CHECK(!mcode_dir_create(repo_dir, "ext_dir/newdir", err, sizeof err));
        CHECK(!mcode_file_delete(repo_dir, "ext_dir/secret.txt", err, sizeof err));
        CHECK(!mcode_git_discard_file(repo_dir, "ext_dir/secret.txt", true, err, sizeof err));

        /* Symlinked directory must not be traversed by project file listing */
        char (*listed)[512] = NULL;
        int lcnt = mcode_project_list_files(repo_dir, false, &listed, 64);
        for (int i = 0; i < lcnt; ++i) {
            CHECK(strstr(listed[i], "secret.txt") == NULL);
        }
        free(listed);

        /* Deleting the leaf symlink itself removes the link without deleting secret.txt */
        CHECK(mcode_file_delete(repo_dir, "ext_file.txt", err, sizeof err));
        CHECK(mcode_file_stat(out_dir, "secret.txt", NULL, NULL, NULL));
        CHECK(!mcode_file_stat(out_dir, "should_not_exist.txt", NULL, NULL, NULL));
        char check_buf[64] = "";
        read_small_file(secret, check_buf, sizeof check_buf);
        CHECK_STR(check_buf, "TOP_SECRET\n");
    }

    /* 5. Non-deadlocking mcode_proc_write when child ignores stdin and is killed */
    {
        const char *argv[] = { "/bin/sleep", "30", NULL };
        mcode_proc *p = mcode_proc_spawn(&(mcode_proc_desc){
            .argv = argv,
            .merge_stderr = true,
        });
        CHECK(p != NULL);
        if (p) {
            blocked_write_ctx ctx = { .proc = p, .write_returned = false, .write_ok = true };
            mcode_thread_handle th;
            CHECK(mcode_thread_create(&th, blocked_write_thread, &ctx));
            usleep(60000);
            mcode_proc_kill(p);
            mcode_thread_join(th);
            CHECK(ctx.write_returned && !ctx.write_ok);
            mcode_proc_destroy(p);
        }
    }

    /* 6. Codex mcpToolCall object error + AGY ACP tool_name preservation & -32601 reply */
    {
        char tmp_dir[MCODE_PATH_MAX], mock_codex[MCODE_PATH_MAX], mock_agy[MCODE_PATH_MAX], agy_log[MCODE_PATH_MAX];
        make_temp_dir(tmp_dir, sizeof tmp_dir, "agent-reg");
        snprintf(mock_codex, sizeof mock_codex, "%s/mock-codex-mcp.sh", tmp_dir);
        snprintf(mock_agy, sizeof mock_agy, "%s/mock-agy-upd.sh", tmp_dir);
        snprintf(agy_log, sizeof agy_log, "%s/agy-upd.log", tmp_dir);

        FILE *f = fopen(mock_codex, "wb");
        CHECK(f != NULL);
        if (f) {
            fprintf(f,
                "#!/bin/sh\n"
                "while IFS= read -r line; do\n"
                "  case \"$line\" in\n"
                "    *'\"method\":\"initialize\"'*)\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"userAgent\":\"test\"}}\\n'\n"
                "      ;;\n"
                "    *'\"method\":\"thread/start\"'*)\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"thread\":{\"id\":\"ct1\"}}}\\n'\n"
                "      ;;\n"
                "    *'\"method\":\"turn/start\"'*)\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{\"turn\":{\"id\":\"tr1\"}}}\\n'\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"item/started\",\"params\":{\"item\":{\"id\":\"m1\",\"type\":\"mcpToolCall\",\"server\":\"fs\",\"tool\":\"read\"}}}\\n'\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"item/completed\",\"params\":{\"item\":{\"id\":\"m1\",\"type\":\"mcpToolCall\",\"server\":\"fs\",\"tool\":\"read\",\"status\":\"failed\",\"error\":{\"message\":\"MCP boom\"}}}}\\n'\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"turn/completed\",\"params\":{\"turn\":{\"id\":\"tr1\",\"status\":\"completed\"}}}\\n'\n"
                "      exit 0\n"
                "      ;;\n"
                "  esac\n"
                "done\n");
            fclose(f);
            (void)chmod(mock_codex, 0755);
        }

        app_settings st;
        memset(&st, 0, sizeof st);
        snprintf(st.mcode.codex_bin, sizeof st.mcode.codex_bin, "%s", mock_codex);
        mcode_thread tc;
        memset(&tc, 0, sizeof tc);
        tc.agent = APP_AGENT_CODEX;
        snprintf(tc.workdir, sizeof tc.workdir, "%s", tmp_dir);
        char err[128] = "";
        mcode_agent_run *run = mcode_agent_start_ex(&tc, &st, NULL, NULL, "Run MCP", NULL, 0, err, sizeof err);
        CHECK(run != NULL);
        if (run) poll_agent_run_to_completion(run, &tc);
        bool saw_mcp_err = false;
        if (tc.turn_count > 0) {
            for (int bi = 0; bi < tc.turns[0].block_count; ++bi) {
                const mcode_block *b = &tc.turns[0].blocks[bi];
                if (b->kind == MCODE_BLOCK_TOOL && b->status == CUI_TASK_FAILED &&
                    strstr(mcode_str_cstr(&b->output), "MCP boom") != NULL) {
                    saw_mcp_err = true;
                }
            }
        }
        CHECK(saw_mcp_err);
        mcode_thread_free(&tc);

        f = fopen(mock_agy, "wb");
        CHECK(f != NULL);
        if (f) {
            fprintf(f,
                "#!/bin/sh\n"
                ": > '%s'\n"
                "while IFS= read -r line; do\n"
                "  printf '%%s\\n' \"$line\" >> '%s'\n"
                "  case \"$line\" in\n"
                "    *'\"method\":\"initialize\"'*)\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"protocolVersion\":1}}\\n'\n"
                "      ;;\n"
                "    *'\"method\":\"session/new\"'*)\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"sessionId\":\"as1\"}}\\n'\n"
                "      ;;\n"
                "    *'\"method\":\"session/prompt\"'*)\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"update\":{\"sessionUpdate\":\"tool_call\",\"toolCallId\":\"tc1\",\"title\":\"read_file\",\"rawInput\":{\"path\":\"a.c\"}}}}\\n'\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"update\":{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"tc1\",\"status\":\"completed\",\"rawOutput\":\"ok\"}}}\\n'\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":77,\"method\":\"custom/unknown\",\"params\":{}}\\n'\n"
                "      ;;\n"
                "    *'\"id\":77'*)\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":{\"stopReason\":\"end_turn\"}}\\n'\n"
                "      exit 0\n"
                "      ;;\n"
                "  esac\n"
                "done\n",
                agy_log, agy_log);
            fclose(f);
            (void)chmod(mock_agy, 0755);
        }

        snprintf(st.mcode.agy_bin, sizeof st.mcode.agy_bin, "%s", mock_agy);
        mcode_thread ta;
        memset(&ta, 0, sizeof ta);
        ta.agent = APP_AGENT_AGY;
        snprintf(ta.workdir, sizeof ta.workdir, "%s", tmp_dir);
        run = mcode_agent_start_ex(&ta, &st, NULL, NULL, "Test ACP", NULL, 0, err, sizeof err);
        CHECK(run != NULL);
        if (run) poll_agent_run_to_completion(run, &ta);
        bool preserved_tool_name = false;
        if (ta.turn_count > 0) {
            for (int bi = 0; bi < ta.turns[0].block_count; ++bi) {
                const mcode_block *b = &ta.turns[0].blocks[bi];
                if (b->kind == MCODE_BLOCK_TOOL && strcmp(b->tool_name, "read_file") == 0) {
                    preserved_tool_name = true;
                }
            }
        }
        CHECK(preserved_tool_name);
        char rpc_buf[8192] = "";
        read_small_file(agy_log, rpc_buf, sizeof rpc_buf);
        CHECK(strstr(rpc_buf, "-32601") != NULL);
        mcode_thread_free(&ta);
    }
#endif
}

static void test_github_helpers(void) {
    char login[64] = "";
    const char *user_json = "{\"login\":\"OctoCat\",\"id\":1,\"name\":null}";
    CHECK(mcode_github_parse_user_json(user_json, strlen(user_json), login, sizeof login));
    CHECK_STR(login, "OctoCat");
    CHECK(!mcode_github_parse_user_json("{\"login\":null}", 14, login, sizeof login));
    CHECK(!mcode_github_parse_user_json("not json", 8, login, sizeof login));

    const char *repos_json =
        "["
        "{\"name\":\"mcode\",\"full_name\":\"mzgs/mcode\","
        " \"description\":\"Line 1\\n\\tLine 2  \","
        " \"clone_url\":\"https://github.com/mzgs/mcode.git\","
        " \"ssh_url\":\"git@github.com:mzgs/mcode.git\","
        " \"language\":\"C\",\"pushed_at\":\"2026-12-14T07:53:23Z\","
        " \"stargazers_count\":42,\"private\":false,\"fork\":false,\"archived\":false},"
        "{\"name\":\"secret-app\",\"full_name\":\"acme/secret-app\","
        " \"description\":null,\"language\":null,"
        " \"clone_url\":\"https://github.com/acme/secret-app.git\","
        " \"private\":true,\"fork\":true,\"archived\":true},"
        "{\"name\":\"\",\"full_name\":\"bad/empty\"}"
        "]";
    mcode_github_repo repos[4];
    int n = mcode_github_parse_repos_json(repos_json, strlen(repos_json), repos, 4);
    CHECK(n == 2);
    CHECK_STR(repos[0].name, "mcode");
    CHECK_STR(repos[0].full_name, "mzgs/mcode");
    CHECK_STR(repos[0].description, "Line 1 Line 2");
    CHECK_STR(repos[0].language, "C");
    CHECK(repos[0].stars == 42 && !repos[0].is_private && !repos[0].is_archived);
    CHECK_STR(repos[1].name, "secret-app");
    CHECK_STR(repos[1].full_name, "acme/secret-app");
    CHECK_STR(repos[1].description, "");
    CHECK_STR(repos[1].language, "");
    CHECK(repos[1].is_private && repos[1].is_fork && repos[1].is_archived);
    CHECK(mcode_github_parse_repos_json(repos_json, strlen(repos_json), repos, 1) == 1);

    mcode_github_user uinfo;
    memset(&uinfo, 0, sizeof uinfo);
    const char *full_user_json =
        "{\"login\":\"OctoCat\",\"id\":12345,\"name\":\"The Octocat\",\"email\":\"octo@github.com\"}";
    CHECK(mcode_github_parse_user_info(full_user_json, strlen(full_user_json), &uinfo));
    CHECK_STR(uinfo.login, "OctoCat");
    CHECK_STR(uinfo.name, "The Octocat");
    CHECK_STR(uinfo.email, "octo@github.com");
    CHECK(uinfo.id == 12345);
    CHECK(mcode_github_parse_user_info(user_json, strlen(user_json), &uinfo));
    CHECK_STR(uinfo.login, "OctoCat");
    CHECK_STR(uinfo.name, "");
    CHECK_STR(uinfo.email, "");
    CHECK(uinfo.id == 1);

    char pr_url[256] = "";
    const char *pr_json = "{\"html_url\":\"https://github.com/mzgs/mcode/pull/77\",\"number\":77}";
    CHECK(mcode_github_parse_pr_url(pr_json, strlen(pr_json), pr_url, sizeof pr_url));
    CHECK_STR(pr_url, "https://github.com/mzgs/mcode/pull/77");
    const char *bad_pr_json = "{\"html_url\":\"http://evil.example/pr\"}";
    CHECK(!mcode_github_parse_pr_url(bad_pr_json, strlen(bad_pr_json), pr_url, sizeof pr_url));
    CHECK(!mcode_github_parse_pr_url("{}", 2, pr_url, sizeof pr_url));

    char def_branch[64] = "";
    const char *main_branch_json = "{\"default_branch\":\"main\"}";
    CHECK(mcode_github_parse_default_branch(main_branch_json, strlen(main_branch_json), def_branch, sizeof def_branch));
    CHECK_STR(def_branch, "main");
    const char *bad_branch_json = "{\"default_branch\":\"bad branch\"}";
    CHECK(!mcode_github_parse_default_branch(bad_branch_json, strlen(bad_branch_json), def_branch, sizeof def_branch));

    char api_err[256] = "";
    const char *err401_json = "{\"message\":\"Bad credentials\"}";
    mcode_github_format_api_error(401, err401_json, strlen(err401_json), NULL, api_err, sizeof api_err);
    CHECK(strstr(api_err, "Invalid or expired") != NULL);
    const char *err422_json = "{\"message\":\"Validation Failed\",\"errors\":[{\"message\":\"A pull request already exists\"}]}";
    mcode_github_format_api_error(422, err422_json, strlen(err422_json), NULL, api_err, sizeof api_err);
    CHECK(strstr(api_err, "already exists") != NULL);
    mcode_github_format_api_error(0, NULL, 0, "Connection refused", api_err, sizeof api_err);
    CHECK(strstr(api_err, "Connection refused") != NULL);

    char slug[192] = "";
    CHECK(mcode_github_extract_owner_repo("https://github.com/Mzgs/Mcode.git", slug, sizeof slug));
    CHECK_STR(slug, "mzgs/mcode");
    CHECK(mcode_github_extract_owner_repo("https://github.com/Mzgs/Mcode/", slug, sizeof slug));
    CHECK_STR(slug, "mzgs/mcode");
    CHECK(mcode_github_extract_owner_repo("git@github.com:Acme/Secret-App.git", slug, sizeof slug));
    CHECK_STR(slug, "acme/secret-app");
    CHECK(mcode_github_extract_owner_repo("ssh://git@github.com/Acme/Secret-App.git", slug, sizeof slug));
    CHECK_STR(slug, "acme/secret-app");
    CHECK(mcode_github_extract_owner_repo("https://github.com/org_1/repo.js.git", slug, sizeof slug));
    CHECK_STR(slug, "org_1/repo.js");
    CHECK(!mcode_github_extract_owner_repo("https://gitlab.com/acme/repo.git", slug, sizeof slug));
    CHECK(!mcode_github_extract_owner_repo("https://github.com/only-owner", slug, sizeof slug));
    CHECK(!mcode_github_extract_owner_repo("https://github.com/a/b/extra", slug, sizeof slug));
    CHECK(!mcode_github_extract_owner_repo("https://github.com/acme/repo?tab=readme", slug, sizeof slug));
    CHECK(!mcode_github_extract_owner_repo("https://github.com/acme/..", slug, sizeof slug));
    CHECK(!mcode_github_extract_owner_repo("https://github.com/acme/bad name", slug, sizeof slug));

    /* Token store trimming, validation, and identity cache reset */
    {
        char got_tok[128] = "";
        char id_name[64] = "", id_email[128] = "";
        mcode_git_set_github_token("  tok123 \r\n");
        CHECK(mcode_git_get_github_token(got_tok, sizeof got_tok));
        CHECK_STR(got_tok, "tok123");
        mcode_git_set_github_identity("Octo Cat", "octo@example.com");
        CHECK(mcode_git_get_github_identity(id_name, sizeof id_name, id_email, sizeof id_email));
        CHECK_STR(id_name, "Octo Cat");
        CHECK_STR(id_email, "octo@example.com");

        /* Unsafe tokens with whitespace or control chars are ignored/cleared */
        mcode_git_set_github_token("bad token");
        CHECK(!mcode_git_get_github_token(got_tok, sizeof got_tok));
        CHECK(!mcode_git_get_github_identity(id_name, sizeof id_name, id_email, sizeof id_email));

        /* Git auth env builds Basic x-access-token extraheader + optional SSH rewrite & GITHUB_TOKEN */
        mcode_git_auth_env aenv;
        CHECK(mcode_git_auth_env_build(&aenv, "tok123", 0, true, true, true));
        bool found_hdr = false, found_ssh = false, found_tok = false, found_prompt = false;
        for (int i = 0; i < aenv.count; ++i) {
            if (strstr(aenv.ptrs[i], "Authorization: Basic eC1hY2Nlc3MtdG9rZW46dG9rMTIz")) found_hdr = true;
            if (strstr(aenv.ptrs[i], "git@github.com:")) found_ssh = true;
            if (strcmp(aenv.ptrs[i], "GITHUB_TOKEN=tok123") == 0) found_tok = true;
            if (strcmp(aenv.ptrs[i], "GIT_TERMINAL_PROMPT=0") == 0) found_prompt = true;
        }
        CHECK(found_hdr && found_ssh && found_tok && found_prompt);

        /* Verify git itself resolves the extraheader for GitHub URLs without touching .git/config */
        const char *cfg_argv[] = {
            "git", "config", "--get-urlmatch", "http.extraheader",
            "https://github.com/mzgs/Mcode.git", NULL
        };
        int cfg_rc = -1;
        char *cfg_out = NULL;
        bool cfg_ran = mcode_proc_run_capture_env(cfg_argv, NULL, aenv.ptrs, false,
                                                  &cfg_rc, &cfg_out, NULL);
        CHECK(cfg_ran && cfg_rc == 0 && cfg_out != NULL);
        if (cfg_out) {
            CHECK(strstr(cfg_out, "Authorization: Basic eC1hY2Nlc3MtdG9rZW46dG9rMTIz") != NULL);
            free(cfg_out);
        }
        mcode_git_auth_env_free(&aenv);

#ifndef _WIN32
        /* Duplicate inherited GIT_CONFIG_* extraheaders must never produce duplicate Authorization headers (HTTP 400). */
        {
            char *saved_cnt = getenv("GIT_CONFIG_COUNT") ? strdup(getenv("GIT_CONFIG_COUNT")) : NULL;
            char *saved_k[6] = {0}, *saved_v[6] = {0};
            for (int i = 0; i < 6; ++i) {
                char kn[32], vn[32];
                snprintf(kn, sizeof kn, "GIT_CONFIG_KEY_%d", i);
                snprintf(vn, sizeof vn, "GIT_CONFIG_VALUE_%d", i);
                if (getenv(kn)) saved_k[i] = strdup(getenv(kn));
                if (getenv(vn)) saved_v[i] = strdup(getenv(vn));
            }

            setenv("GIT_CONFIG_COUNT", "4", 1);
            setenv("GIT_CONFIG_KEY_0", "http.https://github.com/.extraheader", 1);
            setenv("GIT_CONFIG_VALUE_0", "Authorization: Basic T0xEMQ==", 1);
            setenv("GIT_CONFIG_KEY_1", "credential.https://github.com.helper", 1);
            setenv("GIT_CONFIG_VALUE_1", "", 1);
            setenv("GIT_CONFIG_KEY_2", "http.https://github.com/.extraheader", 1);
            setenv("GIT_CONFIG_VALUE_2", "Authorization: Basic T0xEMg==", 1);
            setenv("GIT_CONFIG_KEY_3", "credential.https://github.com.helper", 1);
            setenv("GIT_CONFIG_VALUE_3", "", 1);
            unsetenv("GIT_CONFIG_KEY_4");
            unsetenv("GIT_CONFIG_VALUE_4");

            mcode_git_auth_env dedup;
            CHECK(mcode_git_auth_env_build(&dedup, "tok456", -1, true, false, false));
            const char *all_argv[] = {
                "git", "config", "--get-all", "http.https://github.com/.extraheader", NULL
            };
            int arc = -1;
            char *aout = NULL;
            CHECK(mcode_proc_run_capture_env(all_argv, NULL, dedup.ptrs, false, &arc, &aout, NULL) && arc == 0);
            if (aout) {
                /* Count active (non-empty) headers after the final empty reset line. */
                int active = 0;
                bool has_new = false;
                char *p = aout;
                while (*p) {
                    char *nl = strchr(p, '\n');
                    if (nl) *nl = '\0';
                    if (p[0] == '\0') {
                        active = 0;
                        has_new = false;
                    } else {
                        ++active;
                        if (strstr(p, "Authorization: Basic eC1hY2Nlc3MtdG9rZW46dG9rNDU2")) has_new = true;
                    }
                    if (!nl) break;
                    p = nl + 1;
                }
                CHECK(active == 1 && has_new);
                free(aout);
            }

            /* Apply dedup env and call build a second time: GIT_CONFIG_COUNT must stay stable (no growth). */
            for (int i = 0; i < dedup.count; ++i) {
                char *eq = strchr(dedup.owned[i], '=');
                if (eq) {
                    *eq = '\0';
                    setenv(dedup.owned[i], eq + 1, 1);
                    *eq = '=';
                }
            }
            const char *cnt_after_1 = getenv("GIT_CONFIG_COUNT");
            char cnt1_copy[16] = "";
            if (cnt_after_1) snprintf(cnt1_copy, sizeof cnt1_copy, "%s", cnt_after_1);
            mcode_git_auth_env_free(&dedup);

            mcode_git_auth_env nested;
            CHECK(mcode_git_auth_env_build(&nested, "tok789", -1, true, false, false));
            char expected_cnt[32];
            snprintf(expected_cnt, sizeof expected_cnt, "GIT_CONFIG_COUNT=%s", cnt1_copy);
            bool kept_same_count = false;
            for (int i = 0; i < nested.count; ++i) {
                if (strcmp(nested.ptrs[i], expected_cnt) == 0) kept_same_count = true;
            }
            CHECK(kept_same_count);
            mcode_git_auth_env_free(&nested);

            /* Restore test process env */
            if (saved_cnt) { setenv("GIT_CONFIG_COUNT", saved_cnt, 1); free(saved_cnt); }
            else unsetenv("GIT_CONFIG_COUNT");
            for (int i = 0; i < 6; ++i) {
                char kn[32], vn[32];
                snprintf(kn, sizeof kn, "GIT_CONFIG_KEY_%d", i);
                snprintf(vn, sizeof vn, "GIT_CONFIG_VALUE_%d", i);
                if (saved_k[i]) { setenv(kn, saved_k[i], 1); free(saved_k[i]); } else unsetenv(kn);
                if (saved_v[i]) { setenv(vn, saved_v[i], 1); free(saved_v[i]); } else unsetenv(vn);
            }
        }
#endif

        /* HTTP helper enforces HTTPS-only, public hosts, and safe bearer tokens */
        app_http_response resp;
        CHECK(!app_http_https_request("GET", "http://api.github.com/user", "tok123",
                                      NULL, NULL, NULL, 0, 4096, NULL, NULL, &resp));
        CHECK(resp.status_code == 0 && resp.error[0] != '\0');
        free(resp.body);
        CHECK(!app_http_https_request("GET", "https://127.0.0.1/user", "tok123",
                                      NULL, NULL, NULL, 0, 4096, NULL, NULL, &resp));
        CHECK(resp.status_code == 0 && resp.error[0] != '\0');
        free(resp.body);
        CHECK(!app_http_https_request("GET", "https://api.github.com/user", "bad\r\nX-Inject: 1",
                                      NULL, NULL, NULL, 0, 4096, NULL, NULL, &resp));
        CHECK(resp.status_code == 0 && resp.error[0] != '\0');
        free(resp.body);

#ifndef _WIN32
        /* Commit fallback uses cached GitHub identity when git user.name/user.email are missing */
        {
            char cdir[MCODE_PATH_MAX];
            make_temp_dir(cdir, sizeof cdir, "git-commit-gh-id");
            const char *init_argv[] = { "git", "init", "-q", NULL };
            int irc = -1;
            char *iout = NULL;
            CHECK(mcode_proc_run_capture(init_argv, cdir, true, &irc, &iout, NULL) && irc == 0);
            free(iout);

            char fpath[MCODE_PATH_MAX];
            snprintf(fpath, sizeof fpath, "%s/hello.txt", cdir);
            FILE *hf = fopen(fpath, "wb");
            CHECK(hf != NULL);
            if (hf) { fputs("hello\n", hf); fclose(hf); }

            char cerr[256] = "";
            CHECK(mcode_git_stage_all(cdir, cerr, sizeof cerr));

            const char *old_global = getenv("GIT_CONFIG_GLOBAL");
            const char *old_nosys = getenv("GIT_CONFIG_NOSYSTEM");
            const char *old_email = getenv("EMAIL");
            char saved_global[MCODE_PATH_MAX] = "";
            char saved_nosys[64] = "";
            char saved_email[192] = "";
            bool had_global = old_global != NULL;
            bool had_nosys = old_nosys != NULL;
            bool had_email = old_email != NULL;
            if (had_global) snprintf(saved_global, sizeof saved_global, "%s", old_global);
            if (had_nosys) snprintf(saved_nosys, sizeof saved_nosys, "%s", old_nosys);
            if (had_email) snprintf(saved_email, sizeof saved_email, "%s", old_email);

            /* Even when git could auto-detect an email (e.g. macOS .local hostname or EMAIL env),
             * GitHub fallback must still apply when user.name/user.email are not configured. */
            setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1);
            setenv("GIT_CONFIG_NOSYSTEM", "1", 1);
            setenv("EMAIL", "auto@machine.local", 1);
            mcode_git_set_github_identity("Octo Fallback", "42+octo@users.noreply.github.com");
            CHECK(mcode_git_commit_staged(cdir, "test fallback author", cerr, sizeof cerr));
            if (had_global) setenv("GIT_CONFIG_GLOBAL", saved_global, 1);
            else unsetenv("GIT_CONFIG_GLOBAL");
            if (had_nosys) setenv("GIT_CONFIG_NOSYSTEM", saved_nosys, 1);
            else unsetenv("GIT_CONFIG_NOSYSTEM");
            if (had_email) setenv("EMAIL", saved_email, 1);
            else unsetenv("EMAIL");

            const char *log_argv[] = { "git", "log", "-1", "--format=%an <%ae>", NULL };
            int lrc = -1;
            char *lout = NULL;
            CHECK(mcode_proc_run_capture(log_argv, cdir, false, &lrc, &lout, NULL) && lrc == 0 && lout != NULL);
            if (lout) {
                CHECK(strstr(lout, "Octo Fallback <42+octo@users.noreply.github.com>") != NULL);
                free(lout);
            }

            /* Explicit repo user.name/user.email still take precedence over GitHub fallback */
            const char *cfg_name[] = { "git", "config", "user.name", "Local Author", NULL };
            const char *cfg_email[] = { "git", "config", "user.email", "local@example.com", NULL };
            CHECK(mcode_proc_run_capture(cfg_name, cdir, true, &irc, NULL, NULL) && irc == 0);
            CHECK(mcode_proc_run_capture(cfg_email, cdir, true, &irc, NULL, NULL) && irc == 0);
            hf = fopen(fpath, "ab");
            CHECK(hf != NULL);
            if (hf) { fputs("more\n", hf); fclose(hf); }
            CHECK(mcode_git_stage_all(cdir, cerr, sizeof cerr));
            CHECK(mcode_git_commit_staged(cdir, "test explicit author", cerr, sizeof cerr));
            lout = NULL;
            CHECK(mcode_proc_run_capture(log_argv, cdir, false, &lrc, &lout, NULL) && lrc == 0 && lout != NULL);
            if (lout) {
                CHECK(strstr(lout, "Local Author <local@example.com>") != NULL);
                free(lout);
            }
        }
#endif
        mcode_git_set_github_token("");
        mcode_git_set_github_identity("", "");
    }
}

static void test_store_concurrent_project_save(void) {
    char dir[MCODE_PATH_MAX], p1_dir[MCODE_PATH_MAX], p2_dir[MCODE_PATH_MAX], db_path[MCODE_PATH_MAX];
    make_temp_dir(dir, sizeof dir, "store-concurrent-proj");
    snprintf(p1_dir, sizeof p1_dir, "%s/Alpha", dir);
    snprintf(p2_dir, sizeof p2_dir, "%s/COMPUTER", dir);
    snprintf(db_path, sizeof db_path, "%s/mcode.db", dir);
#ifdef _WIN32
    (void)_mkdir(p1_dir);
    (void)_mkdir(p2_dir);
#else
    (void)mkdir(p1_dir, 0755);
    (void)mkdir(p2_dir, 0755);
#endif

    /* Seed DB with one project */
    mcode_store seed;
    mcode_store_init(&seed);
    mcode_project *p1 = mcode_store_add_project(&seed, p1_dir, "Alpha");
    CHECK(p1 != NULL);
    CHECK(mcode_store_save(&seed, db_path));
    char p1_id[MCODE_ID_MAX] = "";
    if (p1) snprintf(p1_id, sizeof p1_id, "%s", p1->id);
    mcode_store_free(&seed);

    /* Two concurrent instances load the same DB */
    mcode_store inst_a, inst_b;
    mcode_store_init(&inst_a);
    mcode_store_init(&inst_b);
    CHECK(mcode_store_load(&inst_a, db_path));
    CHECK(mcode_store_load(&inst_b, db_path));

    /* Instance B creates a new project and starts a thread, then saves */
    mcode_project *p2 = mcode_store_add_project(&inst_b, p2_dir, "COMPUTER");
    CHECK(p2 != NULL);
    char p2_id[MCODE_ID_MAX] = "";
    char t2_id[MCODE_ID_MAX] = "";
    if (p2) {
        snprintf(p2_id, sizeof p2_id, "%s", p2->id);
        mcode_thread *t2 = mcode_store_add_thread(&inst_b, p2, "SSH Check",
                                                  APP_AGENT_CLAUDE, "", false, p2_dir, "");
        CHECK(t2 != NULL);
        if (t2) {
            snprintf(t2_id, sizeof t2_id, "%s", t2->id);
            (void)mcode_thread_add_turn(t2, "check server");
        }
    }
    CHECK(mcode_store_save(&inst_b, db_path));

    /* Stale Instance A (which never saw COMPUTER) saves on shutdown:
     * must NOT wipe projects created by Instance B. */
    CHECK(mcode_store_save(&inst_a, db_path));
    mcode_store_free(&inst_a);
    mcode_store_free(&inst_b);

    /* Fresh load must see BOTH Alpha and COMPUTER with its thread */
    mcode_store inst_c;
    mcode_store_init(&inst_c);
    CHECK(mcode_store_load(&inst_c, db_path));
    CHECK(inst_c.project_count == 2);
    CHECK(mcode_store_find_project(&inst_c, p1_id) != NULL);
    CHECK(mcode_store_find_project(&inst_c, p2_id) != NULL);
    CHECK(mcode_store_find_thread(&inst_c, t2_id) != NULL);

    /* Explicit removal must still delete the project and its threads */
    CHECK(mcode_store_remove_project(&inst_c, p2_id));
    CHECK(mcode_store_save(&inst_c, db_path));
    mcode_store_free(&inst_c);

    mcode_store after_del;
    mcode_store_init(&after_del);
    CHECK(mcode_store_load(&after_del, db_path));
    CHECK(after_del.project_count == 1);
    CHECK(mcode_store_find_project(&after_del, p1_id) != NULL);
    CHECK(mcode_store_find_project(&after_del, p2_id) == NULL);
    CHECK(mcode_store_find_thread(&after_del, t2_id) == NULL);
    mcode_store_free(&after_del);
}

static void test_remote_crypto_and_net(void) {
    /* 1. SHA-256("abc") FIPS 180-4 test vector */
    {
        uint8_t digest[32];
        mcode_sha256("abc", 3, digest);
        static const uint8_t want[32] = {
            0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
            0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
        };
        CHECK(memcmp(digest, want, 32) == 0);
    }

    /* 2. HMAC-SHA256 RFC 4231 Test Case 2 */
    {
        uint8_t mac[32];
        mcode_hmac_sha256("Jefe", 4, "what do ya want for nothing?", 28, mac);
        static const uint8_t want[32] = {
            0x5b,0xdc,0xc1,0x46,0xbf,0x60,0x75,0x4e,0x6a,0x04,0x24,0x26,0x08,0x95,0x75,0xc7,
            0x5a,0x00,0x3f,0x08,0x9d,0x27,0x39,0x83,0x9d,0xec,0x58,0xb9,0x64,0xec,0x38,0x43
        };
        CHECK(memcmp(mac, want, 32) == 0);
    }

    /* 3. ChaCha20-Poly1305 RFC 7539 Section 2.8.2 test vector + tamper checks */
    {
        static const uint8_t key[32] = {
            0x80,0x81,0x82,0x83,0x84,0x85,0x86,0x87,0x88,0x89,0x8a,0x8b,0x8c,0x8d,0x8e,0x8f,
            0x90,0x91,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0x9b,0x9c,0x9d,0x9e,0x9f
        };
        static const uint8_t nonce[12] = {
            0x07,0x00,0x00,0x00,0x40,0x41,0x42,0x43,0x44,0x45,0x46,0x47
        };
        static const uint8_t aad[12] = {
            0x50,0x51,0x52,0x53,0xc0,0xc1,0xc2,0xc3,0xc4,0xc5,0xc6,0xc7
        };
        static const char plain[] =
            "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
        size_t plen = sizeof(plain) - 1;
        uint8_t cipher[256], out[256], tag[16];
        mcode_aead_encrypt(key, nonce, aad, sizeof aad, plain, plen, cipher, tag);
        static const uint8_t want_tag[16] = {
            0x1a,0xe1,0x0b,0x59,0x4f,0x09,0xe2,0x6a,0x7e,0x90,0x2e,0xcb,0xd0,0x60,0x06,0x91
        };
        CHECK(memcmp(tag, want_tag, 16) == 0);
        CHECK(mcode_aead_decrypt(key, nonce, aad, sizeof aad, cipher, plen, tag, out));
        CHECK(memcmp(out, plain, plen) == 0);

        /* Tampering ciphertext, tag, or AAD must fail authentication */
        cipher[0] ^= 0x01;
        CHECK(!mcode_aead_decrypt(key, nonce, aad, sizeof aad, cipher, plen, tag, out));
        cipher[0] ^= 0x01;
        tag[15] ^= 0x80;
        CHECK(!mcode_aead_decrypt(key, nonce, aad, sizeof aad, cipher, plen, tag, out));
        tag[15] ^= 0x80;
        uint8_t bad_aad[12];
        memcpy(bad_aad, aad, sizeof aad);
        bad_aad[0] ^= 0x01;
        CHECK(!mcode_aead_decrypt(key, nonce, bad_aad, sizeof bad_aad, cipher, plen, tag, out));
    }

    /* 4. Relay key generation + address parsing */
    {
        char k1[80], k2[80];
        CHECK(mcode_relay_gen_key(k1, sizeof k1));
        CHECK(mcode_relay_gen_key(k2, sizeof k2));
        CHECK(strncmp(k1, "mcr_", 4) == 0 && strlen(k1) == MCODE_RELAY_KEY_STR_LEN);
        CHECK(strcmp(k1, k2) != 0);

        char host[128];
        int port = 0;
        CHECK(mcode_net_parse_addr("92.6.163.21:7420", host, sizeof host, &port));
        CHECK(strcmp(host, "92.6.163.21") == 0 && port == 7420);
        CHECK(mcode_net_parse_addr("92.6.163.21", host, sizeof host, &port));
        CHECK(strcmp(host, "92.6.163.21") == 0 && port == MCODE_RELAY_DEFAULT_PORT);
        CHECK(mcode_net_parse_addr("mcode://[::1]:8443/", host, sizeof host, &port));
        CHECK(strcmp(host, "::1") == 0 && port == 8443);
        CHECK(!mcode_net_parse_addr("bad:99999", host, sizeof host, &port));
    }

    /* 5. Antigravity go-keyring base64/hex codec & strict validation */
    {
        const uint8_t sample[] = "{\"refresh_token\":\"rt-xyz-123\"}";
        char enc[256] = "";
        CHECK(mcode_agy_cred_encode(sample, sizeof(sample) - 1, enc, sizeof enc));
        CHECK(strncmp(enc, "go-keyring-base64:", 18) == 0);
        uint8_t dec[256];
        size_t dlen = 0;
        CHECK(mcode_agy_cred_decode(enc, dec, sizeof dec, &dlen));
        CHECK(dlen == sizeof(sample) - 1 && memcmp(dec, sample, dlen) == 0);

        /* go-keyring-encoded hex support */
        CHECK(mcode_agy_cred_decode("go-keyring-encoded:48656c6c6f", dec, sizeof dec, &dlen));
        CHECK(dlen == 5 && memcmp(dec, "Hello", 5) == 0);

        /* Reject bad prefixes, quotes/newlines, odd hex, and >2560-byte payloads */
        CHECK(!mcode_agy_cred_decode("plain-secret", dec, sizeof dec, &dlen));
        CHECK(!mcode_agy_cred_decode("go-keyring-base64:YWJj\"\n", dec, sizeof dec, &dlen));
        CHECK(!mcode_agy_cred_decode("go-keyring-encoded:abc", dec, sizeof dec, &dlen));
        uint8_t too_big[2561];
        memset(too_big, 'A', sizeof too_big);
        char big_enc[4096];
        CHECK(!mcode_agy_cred_encode(too_big, sizeof too_big, big_enc, sizeof big_enc));
    }
}

static void remote_test_sleep_ms(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    usleep((useconds_t)ms * 1000u);
#endif
}

static void test_remote_relay_serve_and_client(void) {
    char key[80];
    CHECK(mcode_relay_gen_key(key, sizeof key));

    int relay_port = 0;
    char err[256] = "";
    mcode_relay *relay = mcode_relay_start("127.0.0.1", 0, key, false, &relay_port, err, sizeof err);
    CHECK(relay != NULL && relay_port > 0);
    if (!relay) return;

    /* Wrong key must be rejected during handshake */
    {
        mcode_sock bad_fd = mcode_net_connect("127.0.0.1", relay_port, 3000, err, sizeof err);
        CHECK(bad_fd != MCODE_SOCK_INVALID);
        mcode_conn bad_conn;
        CHECK(!mcode_conn_handshake_client(bad_fd, "mcr_wrong_key", 2000, &bad_conn, err, sizeof err));
    }

    char tmp[MCODE_PATH_MAX];
    make_temp_dir(tmp, sizeof tmp, "remote_e2e");

    char wk_dir[MCODE_PATH_MAX], wk_db[MCODE_PATH_MAX], wk_cfg[MCODE_PATH_MAX];
    char wk_home[MCODE_PATH_MAX], cl_home[MCODE_PATH_MAX];
    char cl_db[MCODE_PATH_MAX], proj_dir[MCODE_PATH_MAX];
    snprintf(wk_dir, sizeof wk_dir, "%s/worker", tmp);
    snprintf(wk_home, sizeof wk_home, "%s/wk_home", tmp);
    snprintf(cl_home, sizeof cl_home, "%s/cl_home", tmp);
    snprintf(wk_db, sizeof wk_db, "%s/worker.db", tmp);
    snprintf(wk_cfg, sizeof wk_cfg, "%s/worker-settings.json", tmp);
    snprintf(cl_db, sizeof cl_db, "%s/client.db", tmp);
    snprintf(proj_dir, sizeof proj_dir, "%s/sample-repo", tmp);
    CHECK(mcode_mkdir_p(wk_dir));
    CHECK(mcode_mkdir_p(wk_home));
    CHECK(mcode_mkdir_p(cl_home));
    CHECK(mcode_mkdir_p(proj_dir));

    /* Create fake local ~/.codex/auth.json for Codex auth sync test */
    {
        char cdir[MCODE_PATH_MAX], cfile[MCODE_PATH_MAX];
        snprintf(cdir, sizeof cdir, "%s/.codex", cl_home);
        snprintf(cfile, sizeof cfile, "%s/.codex/auth.json", cl_home);
        CHECK(mcode_mkdir_p(cdir));
        FILE *cf = fopen(cfile, "wb");
        CHECK(cf != NULL);
        if (cf) {
            fputs("{\"tokens\":{\"access_token\":\"codex-sync-tok-99\"}}", cf);
            fclose(cf);
        }
    }

#ifndef _WIN32
    /* Create a lightweight mock claude CLI that emits a valid stream-json turn */
    char mock_cli[MCODE_PATH_MAX];
    snprintf(mock_cli, sizeof mock_cli, "%s/mock_claude.sh", tmp);
    {
        FILE *f = fopen(mock_cli, "wb");
        CHECK(f != NULL);
        if (f) {
            fputs("#!/bin/sh\n"
                  "echo '{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"sess-rem-1\"}'\n"
                  "echo '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"Hello from remote Windows worker!\"}]}}'\n"
                  "echo '{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,\"total_cost_usd\":0.01}'\n",
                  f);
            fclose(f);
            chmod(mock_cli, 0755);
        }
    }
    /* Create a mock agy CLI that handles `login --status` and `login --no-browser` */
    char mock_agy[MCODE_PATH_MAX], agy_flag[MCODE_PATH_MAX];
    snprintf(mock_agy, sizeof mock_agy, "%s/mock_agy.sh", tmp);
    snprintf(agy_flag, sizeof agy_flag, "%s/agy_signed_in", wk_home);
    {
        FILE *f = fopen(mock_agy, "wb");
        CHECK(f != NULL);
        if (f) {
            fprintf(f,
                    "#!/bin/sh\n"
                    "if [ \"$1\" = \"login\" ] && [ \"$2\" = \"--status\" ]; then\n"
                    "  [ -f \"%s\" ] && exit 0 || exit 1\n"
                    "fi\n"
                    "if [ \"$1\" = \"login\" ] && [ \"$2\" = \"--no-browser\" ]; then\n"
                    "  echo 'Open https://accounts.google.com/o/oauth2/test-agy to sign in'\n"
                    "  read code\n"
                    "  if [ \"$code\" = \"AGY-CODE-42\" ]; then\n"
                    "    touch \"%s\"\n"
                    "    exit 0\n"
                    "  fi\n"
                    "  exit 1\n"
                    "fi\n"
                    "exit 0\n",
                    agy_flag, agy_flag);
            fclose(f);
            chmod(mock_agy, 0755);
        }
    }
    {
        app_settings ws;
        memset(&ws, 0, sizeof ws);
        ws.mcode.default_agent = APP_AGENT_CLAUDE;
        snprintf(ws.mcode.claude_bin, sizeof ws.mcode.claude_bin, "%s", mock_cli);
        snprintf(ws.mcode.codex_bin, sizeof ws.mcode.codex_bin, "codex");
        snprintf(ws.mcode.agy_bin, sizeof ws.mcode.agy_bin, "%s", mock_agy);
        CHECK(app_settings_save(&ws, wk_cfg));
    }
#endif

    /* Test --key-file loading in mcode_serve_start */
    char key_file[MCODE_PATH_MAX];
    snprintf(key_file, sizeof key_file, "%s/worker.key", tmp);
    {
        FILE *kf = fopen(key_file, "wb");
        CHECK(kf != NULL);
        if (kf) {
            fprintf(kf, "%s\n", key);
            fclose(kf);
        }
    }

    mcode_serve_opts sopts;
    memset(&sopts, 0, sizeof sopts);
    snprintf(sopts.relay_addr, sizeof sopts.relay_addr, "127.0.0.1:%d", relay_port);
    snprintf(sopts.key_file, sizeof sopts.key_file, "%s", key_file);
    snprintf(sopts.worker_name, sizeof sopts.worker_name, "win-pc");
    snprintf(sopts.worker_id, sizeof sopts.worker_id, "win-pc");
    snprintf(sopts.settings_path, sizeof sopts.settings_path, "%s", wk_cfg);
    snprintf(sopts.db_path, sizeof sopts.db_path, "%s", wk_db);
    snprintf(sopts.home_override, sizeof sopts.home_override, "%s", wk_home);
    sopts.skip_update_check = true;
    sopts.verbose = false;

    mcode_serve *srv = mcode_serve_start(&sopts, err, sizeof err);
    CHECK(srv != NULL);

    mcode_remote_client *rc = mcode_remote_create();
    CHECK(rc != NULL);
    mcode_remote_configure(rc, true, sopts.relay_addr, key);

    mcode_store cl_store;
    mcode_store_init(&cl_store);

    /* Wait up to 4s for worker + client to connect and sync */
    for (int i = 0; i < 160; ++i) {
        (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
        const mcode_remote_worker *ww = mcode_remote_find_worker(rc, "win-pc");
        if (ww && ww->online && ww->state_synced) break;
        remote_test_sleep_ms(25);
    }
    CHECK(mcode_serve_is_connected(srv));
    CHECK(mcode_remote_worker_count(rc) == 1);
    const mcode_remote_worker *w = mcode_remote_worker_at(rc, 0);
    CHECK(w != NULL && strcmp(w->name, "win-pc") == 0);
    CHECK(w != NULL && w->supports_app_update_rpc);
    CHECK(w != NULL && strcmp(w->app_version, APP_VERSION) == 0);
    CHECK(w != NULL && w->app_update_state == MCODE_REMOTE_APP_UPDATE_IDLE);

    /* Check remote CLI update-check RPC cleanly */
    CHECK(mcode_remote_check_cli_updates(rc, "win-pc"));
    remote_test_sleep_ms(60);
    (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);

    /* Sync Codex auth.json from local cl_home to remote wk_home */
    {
        char serr[192] = "";
        CHECK(mcode_remote_sync_codex_auth(rc, "win-pc", cl_home, serr, sizeof serr));
        bool synced = false;
        for (int i = 0; i < 120; ++i) {
            (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
            const mcode_remote_worker *ww = mcode_remote_find_worker(rc, "win-pc");
            if (ww && ww->cli_auth[APP_AGENT_CODEX] == 1) { synced = true; break; }
            remote_test_sleep_ms(25);
        }
        CHECK(synced);
        char dst_auth[MCODE_PATH_MAX];
        snprintf(dst_auth, sizeof dst_auth, "%s/.codex/auth.json", wk_home);
        FILE *df = fopen(dst_auth, "rb");
        CHECK(df != NULL);
        if (df) {
            char abuf[256] = "";
            size_t an = fread(abuf, 1, sizeof abuf - 1, df);
            fclose(df);
            abuf[an] = '\0';
            CHECK(strstr(abuf, "codex-sync-tok-99") != NULL);
        }
    }

    /* Sync Antigravity go-keyring credential over encrypted relay */
    {
        const uint8_t raw_agy[] = "{\"token\":\"agy-sync-test-77\"}";
        char enc_agy[256] = "";
        CHECK(mcode_agy_cred_encode(raw_agy, sizeof(raw_agy) - 1, enc_agy, sizeof enc_agy));
        char aerr[192] = "";
        CHECK(mcode_remote_sync_agy_auth(rc, "win-pc", enc_agy, aerr, sizeof aerr));
        bool agy_synced = false;
        for (int i = 0; i < 120; ++i) {
            (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
            const mcode_remote_worker *ww = mcode_remote_find_worker(rc, "win-pc");
            if (ww && ww->cli_auth[APP_AGENT_AGY] == 1) { agy_synced = true; break; }
            remote_test_sleep_ms(25);
        }
        CHECK(agy_synced);
        char kt_path[MCODE_PATH_MAX];
        snprintf(kt_path, sizeof kt_path, "%s/.agy_keyring_test", wk_home);
        FILE *kf = fopen(kt_path, "rb");
        CHECK(kf != NULL);
        if (kf) {
            char kbuf[128] = "";
            size_t kn = fread(kbuf, 1, sizeof kbuf - 1, kf);
            fclose(kf);
            kbuf[kn] = '\0';
            CHECK(strcmp(kbuf, "{\"token\":\"agy-sync-test-77\"}") == 0);
        }
    }

    /* Set Claude token on remote worker */
    {
        CHECK(mcode_remote_set_claude_token(rc, "win-pc", "sk-ant-api03-test-key"));
        bool claude_ok = false;
        for (int i = 0; i < 120; ++i) {
            (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
            const mcode_remote_worker *ww = mcode_remote_find_worker(rc, "win-pc");
            if (ww && ww->cli_auth[APP_AGENT_CLAUDE] == 1) { claude_ok = true; break; }
            remote_test_sleep_ms(25);
        }
        CHECK(claude_ok);
    }

#ifndef _WIN32
    /* Interactive Antigravity remote sign-in (`agy login --no-browser`) */
    {
        CHECK(mcode_remote_start_login(rc, "win-pc", APP_AGENT_AGY));
        bool got_url = false;
        for (int i = 0; i < 160; ++i) {
            (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
            const mcode_remote_auth_prompt *ap = mcode_remote_auth_prompt_get(rc);
            if (ap && ap->active && !ap->waiting_url &&
                strcmp(ap->url, "https://accounts.google.com/o/oauth2/test-agy") == 0) {
                got_url = true;
                break;
            }
            remote_test_sleep_ms(25);
        }
        CHECK(got_url);
        CHECK(mcode_remote_submit_login_code(rc, "win-pc", "AGY-CODE-42"));
        bool agy_signed_in = false;
        for (int i = 0; i < 160; ++i) {
            (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
            const mcode_remote_worker *ww = mcode_remote_find_worker(rc, "win-pc");
            const mcode_remote_auth_prompt *ap = mcode_remote_auth_prompt_get(rc);
            if (ww && ww->cli_auth[APP_AGENT_AGY] == 1 && ap && !ap->active) {
                agy_signed_in = true;
                break;
            }
            remote_test_sleep_ms(25);
        }
        CHECK(agy_signed_in);
    }
#endif

    /* Add remote project and verify mirror appears without polluting local client DB */
    CHECK(mcode_remote_add_project(rc, "win-pc", proj_dir, "WinRepo"));
    for (int i = 0; i < 120 && cl_store.project_count == 0; ++i) {
        (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
        remote_test_sleep_ms(25);
    }
    CHECK(cl_store.project_count == 1);
    CHECK(mcode_project_is_remote(&cl_store.projects[0]));
    CHECK(strcmp(cl_store.projects[0].name, "WinRepo") == 0);

    /* Windows backslash paths must derive leaf folder name rather than storing full path */
    {
        mcode_store win_store;
        mcode_store_init(&win_store);
        mcode_project *wp1 = mcode_store_add_project(&win_store, "C:\\Users\\dev\\MyWinApp", "");
        CHECK(wp1 != NULL);
        if (wp1) CHECK_STR(wp1->name, "MyWinApp");
#ifdef _WIN32
        CHECK(mcode_store_find_project_by_path(&win_store, "C:/Users/dev/MyWinApp") == wp1);
#endif
        mcode_project *wp2 = mcode_store_add_project(&win_store, "C:\\Users\\dev\\TrailingSlash\\", NULL);
        CHECK(wp2 != NULL);
        if (wp2) CHECK_STR(wp2->name, "TrailingSlash");
        mcode_store_free(&win_store);
    }

    /* Remote promotion stays within its worker's slice and never displaces local projects[0] */
    {
        mcode_store ord_store;
        mcode_store_init(&ord_store);
        mcode_project *loc = mcode_store_add_project(&ord_store, proj_dir, "LocalFirst");
        CHECK(loc != NULL);
        ord_store.projects = (mcode_project *)realloc(ord_store.projects, 5 * sizeof *ord_store.projects);
        ord_store.project_cap = 5;
        ord_store.project_count = 5;
        memset(&ord_store.projects[1], 0, 4 * sizeof *ord_store.projects);
        snprintf(ord_store.projects[1].id, MCODE_ID_MAX, "rem:w1:p1");
        snprintf(ord_store.projects[1].remote_worker_id, MCODE_ID_MAX, "w1");
        snprintf(ord_store.projects[1].remote_project_id, MCODE_ID_MAX, "p1");
        snprintf(ord_store.projects[2].id, MCODE_ID_MAX, "rem:w1:p2");
        snprintf(ord_store.projects[2].remote_worker_id, MCODE_ID_MAX, "w1");
        snprintf(ord_store.projects[2].remote_project_id, MCODE_ID_MAX, "p2");
        snprintf(ord_store.projects[3].id, MCODE_ID_MAX, "rem:w2:q1");
        snprintf(ord_store.projects[3].remote_worker_id, MCODE_ID_MAX, "w2");
        snprintf(ord_store.projects[3].remote_project_id, MCODE_ID_MAX, "q1");
        snprintf(ord_store.projects[4].id, MCODE_ID_MAX, "rem:w2:q2");
        snprintf(ord_store.projects[4].remote_worker_id, MCODE_ID_MAX, "w2");
        snprintf(ord_store.projects[4].remote_project_id, MCODE_ID_MAX, "q2");

        mcode_project *moved = mcode_store_move_project_to_top(&ord_store, "rem:w1:p2");
        CHECK(moved == &ord_store.projects[1]);
        CHECK(!mcode_project_is_remote(&ord_store.projects[0]));
        CHECK_STR(ord_store.projects[1].id, "rem:w1:p2");
        CHECK_STR(ord_store.projects[2].id, "rem:w1:p1");
        CHECK_STR(ord_store.projects[3].id, "rem:w2:q1");
        CHECK_STR(ord_store.projects[4].id, "rem:w2:q2");

        moved = mcode_store_move_project_to_top(&ord_store, "rem:w2:q2");
        CHECK(moved == &ord_store.projects[3]);
        CHECK(!mcode_project_is_remote(&ord_store.projects[0]));
        CHECK_STR(ord_store.projects[1].id, "rem:w1:p2");
        CHECK_STR(ord_store.projects[3].id, "rem:w2:q2");
        CHECK_STR(ord_store.projects[4].id, "rem:w2:q1");
        mcode_store_free(&ord_store);
    }

    /* Rename remote project and verify it persists in the worker DB and survives reconnect */
    CHECK(mcode_remote_rename_project(rc, "win-pc", cl_store.projects[0].remote_project_id,
                                      "  Renamed WinRepo  "));
    bool renamed_ok = false;
    for (int i = 0; i < 120; ++i) {
        (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
        if (cl_store.project_count == 1 &&
            strcmp(cl_store.projects[0].name, "Renamed WinRepo") == 0) {
            renamed_ok = true;
            break;
        }
        remote_test_sleep_ms(25);
    }
    CHECK(renamed_ok);
    {
        mcode_store verify_wk;
        mcode_store_init(&verify_wk);
        CHECK(mcode_store_load(&verify_wk, wk_db));
        CHECK(verify_wk.project_count == 1);
        if (verify_wk.project_count == 1) {
            CHECK_STR(verify_wk.projects[0].name, "Renamed WinRepo");
        }
        mcode_store_free(&verify_wk);
    }

    /* Update remote project quick actions & overrides and verify persistence in worker DB & fresh client */
    {
        const mcode_remote_worker *ww = mcode_remote_find_worker(rc, "win-pc");
        CHECK(ww != NULL && ww->supports_project_config_rpc);
        CHECK(cl_store.project_count == 1 && cl_store.projects[0].action_count >= 1);

        /* Protocol unit checks: missing actions keeps local, empty actions clears, dirty/pending protects */
        {
            mcode_project tmp_p;
            memset(&tmp_p, 0, sizeof tmp_p);
            tmp_p.action_count = 1;
            snprintf(tmp_p.actions[0].name, sizeof tmp_p.actions[0].name, "Keep");
            snprintf(tmp_p.actions[0].command, sizeof tmp_p.actions[0].command, "echo keep");
            snprintf(tmp_p.custom_instructions, sizeof tmp_p.custom_instructions, "Orig");

            const char *ljson = "{\"id\":\"p1\",\"name\":\"Old\",\"path\":\"/p\"}";
            yyjson_doc *ldoc = yyjson_read(ljson, strlen(ljson), 0);
            CHECK(ldoc != NULL);
            mcode_remote_apply_project(&tmp_p, yyjson_doc_get_root(ldoc), "w1", "W1");
            yyjson_doc_free(ldoc);
            CHECK(tmp_p.action_count == 1);
            CHECK_STR(tmp_p.actions[0].name, "Keep");
            CHECK_STR(tmp_p.custom_instructions, "Orig");

            tmp_p.remote_config_dirty = true;
            const char *cjson = "{\"id\":\"p1\",\"name\":\"Old\",\"path\":\"/p\",\"actions\":[],\"custom_instructions\":\"Over\"}";
            yyjson_doc *cdoc = yyjson_read(cjson, strlen(cjson), 0);
            CHECK(cdoc != NULL);
            mcode_remote_apply_project(&tmp_p, yyjson_doc_get_root(cdoc), "w1", "W1");
            CHECK(tmp_p.action_count == 1);
            CHECK_STR(tmp_p.custom_instructions, "Orig");
            tmp_p.remote_config_dirty = false;
            snprintf(tmp_p.remote_config_pending_req, sizeof tmp_p.remote_config_pending_req, "pc-99");
            mcode_remote_apply_project(&tmp_p, yyjson_doc_get_root(cdoc), "w1", "W1");
            CHECK(tmp_p.action_count == 1);
            tmp_p.remote_config_pending_req[0] = '\0';
            mcode_remote_apply_project(&tmp_p, yyjson_doc_get_root(cdoc), "w1", "W1");
            yyjson_doc_free(cdoc);
            CHECK(tmp_p.action_count == 0);
            CHECK_STR(tmp_p.custom_instructions, "Over");
        }

        mcode_project *rp = &cl_store.projects[0];
        rp->action_count = 2;
        snprintf(rp->actions[0].name, sizeof rp->actions[0].name, "Build");
        snprintf(rp->actions[0].command, sizeof rp->actions[0].command, "cmake --build build");
        snprintf(rp->actions[1].name, sizeof rp->actions[1].name, "Lint");
        snprintf(rp->actions[1].command, sizeof rp->actions[1].command, "npm run lint");
        snprintf(rp->custom_instructions, sizeof rp->custom_instructions, "Prefer small diffs.");
        snprintf(rp->env_vars, sizeof rp->env_vars, "APP_ENV=remote");
        snprintf(rp->mcp_config_path, sizeof rp->mcp_config_path, "/srv/mcp.json");

        char cfg_req[32] = "";
        CHECK(mcode_remote_update_project_config(rc, rp, cfg_req, sizeof cfg_req));
        CHECK(cfg_req[0] != '\0');
        snprintf(rp->remote_config_pending_req, sizeof rp->remote_config_pending_req, "%s", cfg_req);
        bool cfg_acked = false;
        for (int i = 0; i < 120; ++i) {
            (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
            if (cl_store.project_count == 1 && cl_store.projects[0].remote_config_pending_req[0] == '\0') {
                cfg_acked = true;
                break;
            }
            remote_test_sleep_ms(25);
        }
        CHECK(cfg_acked);

        /* Verify persisted in worker SQLite DB */
        {
            mcode_store verify_wk;
            mcode_store_init(&verify_wk);
            CHECK(mcode_store_load(&verify_wk, wk_db));
            CHECK(verify_wk.project_count == 1);
            if (verify_wk.project_count == 1) {
                CHECK(verify_wk.projects[0].action_count == 2);
                CHECK_STR(verify_wk.projects[0].actions[0].name, "Build");
                CHECK_STR(verify_wk.projects[0].actions[0].command, "cmake --build build");
                CHECK_STR(verify_wk.projects[0].actions[1].name, "Lint");
                CHECK_STR(verify_wk.projects[0].actions[1].command, "npm run lint");
                CHECK_STR(verify_wk.projects[0].custom_instructions, "Prefer small diffs.");
                CHECK_STR(verify_wk.projects[0].env_vars, "APP_ENV=remote");
                CHECK_STR(verify_wk.projects[0].mcp_config_path, "/srv/mcp.json");
            }
            mcode_store_free(&verify_wk);
        }

        /* Simulate a full Mcode client restart with a brand-new remote client & persisted DB */
        {
            char cl_db[MCODE_PATH_MAX];
            snprintf(cl_db, sizeof cl_db, "%s/client_collapse.db", tmp);
            char live_rem_pid[MCODE_ID_MAX];
            snprintf(live_rem_pid, sizeof live_rem_pid, "%s", cl_store.projects[0].id);

            CHECK(mcode_store_set_remote_worker_collapsed(&cl_store, "win-pc", true));
            CHECK(!mcode_store_set_remote_worker_collapsed(&cl_store, "win-pc", true)); /* idempotent */
            CHECK(mcode_store_set_remote_worker_collapsed(&cl_store, "offline-pc", true));
            CHECK(mcode_store_set_remote_project_collapsed(&cl_store, "rem:win-pc:stale_deleted", true));
            CHECK(mcode_store_set_remote_project_collapsed(&cl_store, "rem:offline-pc:proj_off", true));
            cl_store.projects[0].collapsed = true;
            CHECK(mcode_store_save(&cl_store, cl_db));

            /* An offline load+save session must preserve all remote collapse entries intact */
            {
                mcode_store off_store;
                mcode_store_init(&off_store);
                CHECK(mcode_store_load(&off_store, cl_db));
                CHECK(mcode_store_is_remote_worker_collapsed(&off_store, "win-pc"));
                CHECK(mcode_store_is_remote_worker_collapsed(&off_store, "offline-pc"));
                CHECK(mcode_store_is_remote_project_collapsed(&off_store, live_rem_pid));
                CHECK(mcode_store_is_remote_project_collapsed(&off_store, "rem:win-pc:stale_deleted"));
                CHECK(mcode_store_is_remote_project_collapsed(&off_store, "rem:offline-pc:proj_off"));
                CHECK(mcode_store_save(&off_store, cl_db));
                mcode_store_free(&off_store);
            }

            /* Fresh client restart loads DB and restores worker + project collapse state on sync */
            mcode_store fresh_store;
            mcode_store_init(&fresh_store);
            CHECK(mcode_store_load(&fresh_store, cl_db));
            mcode_remote_client *rc2 = mcode_remote_create();
            mcode_remote_configure(rc2, true, sopts.relay_addr, key);
            bool fresh_synced = false;
            for (int i = 0; i < 160; ++i) {
                (void)mcode_remote_poll(rc2, &fresh_store, NULL, 0, NULL, 0);
                const mcode_remote_worker *ww2 = mcode_remote_find_worker(rc2, "win-pc");
                if (ww2 && ww2->state_synced && fresh_store.project_count == 1 &&
                    fresh_store.projects[0].action_count == 2) {
                    fresh_synced = true;
                    break;
                }
                remote_test_sleep_ms(25);
            }
            CHECK(fresh_synced);
            const mcode_remote_worker *ww2 = mcode_remote_find_worker(rc2, "win-pc");
            CHECK(ww2 != NULL && ww2->collapsed);
            if (fresh_store.project_count == 1) {
                CHECK(fresh_store.projects[0].collapsed);
                CHECK_STR(fresh_store.projects[0].actions[0].name, "Build");
                CHECK_STR(fresh_store.projects[0].actions[0].command, "cmake --build build");
                CHECK_STR(fresh_store.projects[0].actions[1].name, "Lint");
                CHECK_STR(fresh_store.projects[0].actions[1].command, "npm run lint");
                CHECK_STR(fresh_store.projects[0].custom_instructions, "Prefer small diffs.");
                CHECK_STR(fresh_store.projects[0].env_vars, "APP_ENV=remote");
                CHECK_STR(fresh_store.projects[0].mcp_config_path, "/srv/mcp.json");
            }
            /* Stale deleted project for win-pc pruned, while offline-pc entries stayed untouched */
            CHECK(!mcode_store_is_remote_project_collapsed(&fresh_store, "rem:win-pc:stale_deleted"));
            CHECK(mcode_store_is_remote_worker_collapsed(&fresh_store, "offline-pc"));
            CHECK(mcode_store_is_remote_project_collapsed(&fresh_store, "rem:offline-pc:proj_off"));

            /* Expanding both and persisting must restore as expanded on the next restart */
            CHECK(mcode_remote_set_worker_collapsed(rc2, "win-pc", false));
            CHECK(mcode_store_set_remote_worker_collapsed(&fresh_store, "win-pc", false));
            if (fresh_store.project_count == 1) fresh_store.projects[0].collapsed = false;
            CHECK(mcode_store_save(&fresh_store, cl_db));
            mcode_remote_destroy(rc2);
            mcode_store_free(&fresh_store);

            mcode_store exp_store;
            mcode_store_init(&exp_store);
            CHECK(mcode_store_load(&exp_store, cl_db));
            mcode_remote_client *rc3 = mcode_remote_create();
            mcode_remote_configure(rc3, true, sopts.relay_addr, key);
            bool exp_synced = false;
            for (int i = 0; i < 160; ++i) {
                (void)mcode_remote_poll(rc3, &exp_store, NULL, 0, NULL, 0);
                const mcode_remote_worker *ww3 = mcode_remote_find_worker(rc3, "win-pc");
                if (ww3 && ww3->state_synced && exp_store.project_count == 1) {
                    exp_synced = true;
                    break;
                }
                remote_test_sleep_ms(25);
            }
            CHECK(exp_synced);
            const mcode_remote_worker *ww3 = mcode_remote_find_worker(rc3, "win-pc");
            CHECK(ww3 != NULL && !ww3->collapsed);
            CHECK(exp_store.project_count == 1 && !exp_store.projects[0].collapsed);
            mcode_remote_destroy(rc3);
            mcode_store_free(&exp_store);

            /* Clean up cl_store collapse flags for subsequent checks */
            cl_store.projects[0].collapsed = false;
            (void)mcode_store_set_remote_worker_collapsed(&cl_store, "win-pc", false);
            (void)mcode_store_set_remote_worker_collapsed(&cl_store, "offline-pc", false);
            (void)mcode_store_set_remote_project_collapsed(&cl_store, live_rem_pid, false);
            (void)mcode_store_set_remote_project_collapsed(&cl_store, "rem:win-pc:stale_deleted", false);
            (void)mcode_store_set_remote_project_collapsed(&cl_store, "rem:offline-pc:proj_off", false);
        }

        /* Clearing all quick actions must persist as 0 actions (not revert to defaults) */
        rp = &cl_store.projects[0];
        rp->action_count = 0;
        CHECK(mcode_remote_update_project_config(rc, rp, cfg_req, sizeof cfg_req));
        snprintf(rp->remote_config_pending_req, sizeof rp->remote_config_pending_req, "%s", cfg_req);
        bool clear_acked = false;
        for (int i = 0; i < 120; ++i) {
            (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
            if (cl_store.project_count == 1 && cl_store.projects[0].remote_config_pending_req[0] == '\0') {
                clear_acked = true;
                break;
            }
            remote_test_sleep_ms(25);
        }
        CHECK(clear_acked);
        CHECK(cl_store.projects[0].action_count == 0);
        {
            mcode_store verify_wk;
            mcode_store_init(&verify_wk);
            CHECK(mcode_store_load(&verify_wk, wk_db));
            CHECK(verify_wk.project_count == 1 && verify_wk.projects[0].action_count == 0);
            mcode_store_free(&verify_wk);
        }

        /* Restore 2 actions so reconnect catch-up at end of test also verifies them */
        rp = &cl_store.projects[0];
        rp->action_count = 2;
        snprintf(rp->actions[0].name, sizeof rp->actions[0].name, "Build");
        snprintf(rp->actions[0].command, sizeof rp->actions[0].command, "cmake --build build");
        snprintf(rp->actions[1].name, sizeof rp->actions[1].name, "Lint");
        snprintf(rp->actions[1].command, sizeof rp->actions[1].command, "npm run lint");
        CHECK(mcode_remote_update_project_config(rc, rp, cfg_req, sizeof cfg_req));
        snprintf(rp->remote_config_pending_req, sizeof rp->remote_config_pending_req, "%s", cfg_req);
        for (int i = 0; i < 120; ++i) {
            (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
            if (cl_store.project_count == 1 && cl_store.projects[0].remote_config_pending_req[0] == '\0') {
                break;
            }
            remote_test_sleep_ms(25);
        }
        CHECK(cl_store.projects[0].remote_config_pending_req[0] == '\0');
    }

    /* Local store save must NOT persist remote mirrors */
    CHECK(mcode_store_save(&cl_store, cl_db));
    {
        mcode_store verify_local;
        mcode_store_init(&verify_local);
        CHECK(mcode_store_load(&verify_local, cl_db));
        CHECK(verify_local.project_count == 0);
        CHECK(verify_local.thread_count == 0);
        mcode_store_free(&verify_local);
    }

    /* Create remote thread */
    char rem_pid[MCODE_ID_MAX];
    snprintf(rem_pid, sizeof rem_pid, "%s", cl_store.projects[0].remote_project_id);
    CHECK(mcode_remote_create_thread(rc, "win-pc", rem_pid, "Remote Codex Test",
                                     APP_AGENT_CLAUDE, "", MCODE_PERM_FULL_ACCESS));
    char sel_tid[MCODE_ID_MAX] = "";
    for (int i = 0; i < 120 && cl_store.thread_count == 0; ++i) {
        char sbuf[MCODE_ID_MAX] = "";
        (void)mcode_remote_poll(rc, &cl_store, NULL, 0, sbuf, sizeof sbuf);
        if (sbuf[0]) snprintf(sel_tid, sizeof sel_tid, "%s", sbuf);
        remote_test_sleep_ms(25);
    }
    CHECK(cl_store.thread_count == 1);
    CHECK(mcode_thread_is_remote(&cl_store.threads[0]));

    /* Create a new remote project folder on the worker (name + location + git init) */
    {
        const mcode_remote_worker *ww = mcode_remote_find_worker(rc, "win-pc");
        CHECK(ww != NULL && ww->default_project_dir[0] != '\0');

        /* Drain notices queued by earlier RPCs so we wait for project.create's notice */
        while (mcode_remote_take_notice(rc, NULL, 0, NULL)) {}

        char create_parent[MCODE_PATH_MAX];
        snprintf(create_parent, sizeof create_parent, "%s/remote-created-root", tmp);
        CHECK(mcode_remote_create_project(rc, "win-pc", create_parent, "  RemoteStarter  ", true));
        int created_idx = -1;
        char notice_msg[256] = "";
        cui_tone notice_tone = CUI_TONE_INFO;
        for (int i = 0; i < 120; ++i) {
            (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
            char nbuf[256] = "";
            cui_tone nt = CUI_TONE_INFO;
            while (mcode_remote_take_notice(rc, nbuf, sizeof nbuf, &nt)) {
                if (nbuf[0]) {
                    snprintf(notice_msg, sizeof notice_msg, "%s", nbuf);
                    notice_tone = nt;
                }
            }
            for (int pi = 0; pi < cl_store.project_count; ++pi) {
                if (strcmp(cl_store.projects[pi].name, "RemoteStarter") == 0) {
                    created_idx = pi;
                    break;
                }
            }
            if (created_idx >= 0 && notice_msg[0]) break;
            remote_test_sleep_ms(25);
        }
        CHECK(created_idx == 0);
        if (created_idx >= 0) {
            CHECK(cl_store.project_count == 2);
            CHECK_STR(cl_store.projects[1].name, "Renamed WinRepo");
            CHECK(mcode_project_is_remote(&cl_store.projects[created_idx]));
            CHECK(cl_store.projects[created_idx].is_git_repo);
            CHECK(strstr(cl_store.projects[created_idx].path, "RemoteStarter") != NULL);
            struct stat st;
            CHECK(stat(cl_store.projects[created_idx].path, &st) == 0);
            char git_dir[MCODE_PATH_MAX];
            snprintf(git_dir, sizeof git_dir, "%s/.git", cl_store.projects[created_idx].path);
            CHECK(stat(git_dir, &st) == 0);
            /* Remove so subsequent single-project assertions stay exact */
            char rpid_created[MCODE_ID_MAX];
            snprintf(rpid_created, sizeof rpid_created, "%s",
                     cl_store.projects[created_idx].remote_project_id);
            CHECK(mcode_remote_remove_project(rc, "win-pc", rpid_created));
            for (int i = 0; i < 120 && cl_store.project_count > 1; ++i) {
                (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
                remote_test_sleep_ms(25);
            }
            CHECK(cl_store.project_count == 1);
        }
        CHECK(notice_tone == CUI_TONE_SUCCESS && strstr(notice_msg, "RemoteStarter") != NULL);

        /* Creating the same folder again must return an error without crashing */
        CHECK(mcode_remote_create_project(rc, "win-pc", create_parent, "RemoteStarter", true));
        char dup_err[192] = "";
        for (int i = 0; i < 120 && !dup_err[0]; ++i) {
            (void)mcode_remote_poll(rc, &cl_store, dup_err, sizeof dup_err, NULL, 0);
            remote_test_sleep_ms(25);
        }
        CHECK(strstr(dup_err, "already exists") != NULL);

        /* Sync GitHub personal access token over encrypted relay */
        {
            char gerr[192] = "";
            CHECK(mcode_remote_sync_github_token(rc, "win-pc", "ghp_test_sync_token_42",
                                                 gerr, sizeof gerr));
            bool github_synced = false;
            for (int i = 0; i < 120; ++i) {
                (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
                const mcode_remote_worker *w2 = mcode_remote_find_worker(rc, "win-pc");
                if (w2 && w2->github_auth == 1 &&
                    strcmp(w2->github_user, "remote-github-user") == 0) {
                    github_synced = true;
                    break;
                }
                remote_test_sleep_ms(25);
            }
            CHECK(github_synced);
            app_settings wk_loaded;
            memset(&wk_loaded, 0, sizeof wk_loaded);
            CHECK(app_settings_load(&wk_loaded, wk_cfg));
            CHECK_STR(wk_loaded.mcode.github_token, "ghp_test_sync_token_42");
        }

        /* Clone a git repository on the remote worker via project.clone RPC */
        {
            char src_repo[MCODE_PATH_MAX];
            snprintf(src_repo, sizeof src_repo, "%s/RemoteStarter", create_parent);
            char clone_parent[MCODE_PATH_MAX];
            snprintf(clone_parent, sizeof clone_parent, "%s/remote-clones", tmp);

            CHECK(mcode_remote_clone_project(rc, "win-pc", src_repo, NULL,
                                             clone_parent, "ClonedRepo"));
            bool clone_ok = false;
            int cloned_idx = -1;
            for (int i = 0; i < 200; ++i) {
                (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
                const mcode_remote_clone_state *cs = mcode_remote_clone_state_get(rc);
                if (cs && cs->done) {
                    clone_ok = cs->ok;
                    break;
                }
                remote_test_sleep_ms(25);
            }
            CHECK(clone_ok);
            mcode_remote_clone_state_clear(rc);
            for (int i = 0; i < 40 && cloned_idx < 0; ++i) {
                (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
                for (int pi = 0; pi < cl_store.project_count; ++pi) {
                    if (strcmp(cl_store.projects[pi].name, "ClonedRepo") == 0) {
                        cloned_idx = pi;
                        break;
                    }
                }
                remote_test_sleep_ms(20);
            }
            CHECK(cloned_idx == 0);
            if (cloned_idx >= 0) {
                CHECK(cl_store.project_count == 2);
                CHECK_STR(cl_store.projects[1].name, "Renamed WinRepo");
                CHECK(cl_store.projects[cloned_idx].is_git_repo);
                char rpid_cloned[MCODE_ID_MAX];
                snprintf(rpid_cloned, sizeof rpid_cloned, "%s",
                         cl_store.projects[cloned_idx].remote_project_id);
                CHECK(mcode_remote_remove_project(rc, "win-pc", rpid_cloned));
                for (int i = 0; i < 120 && cl_store.project_count > 1; ++i) {
                    (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
                    remote_test_sleep_ms(25);
                }
                CHECK(cl_store.project_count == 1);
            }

            /* Cloning into an already-existing folder returns a clean error */
            CHECK(mcode_remote_clone_project(rc, "win-pc", src_repo, NULL,
                                             clone_parent, "ClonedRepo"));
            bool dup_clone_failed = false;
            char dup_clone_err[256] = "";
            for (int i = 0; i < 120; ++i) {
                (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
                const mcode_remote_clone_state *cs = mcode_remote_clone_state_get(rc);
                if (cs && cs->done) {
                    dup_clone_failed = !cs->ok;
                    snprintf(dup_clone_err, sizeof dup_clone_err, "%s", cs->error);
                    break;
                }
                remote_test_sleep_ms(25);
            }
            CHECK(dup_clone_failed);
            CHECK(strstr(dup_clone_err, "already exists") != NULL);
            mcode_remote_clone_state_clear(rc);
        }
    }

#ifndef _WIN32
    /* Start a real remote turn and verify streaming output arrives and completes */
    CHECK(mcode_remote_start_turn(rc, &cl_store.threads[0], "Say hello", NULL, 0, NULL, 0, NULL, 0));
    bool got_reply = false;
    for (int i = 0; i < 200; ++i) {
        (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
        if (cl_store.thread_count > 0 && cl_store.threads[0].turn_count > 0 &&
            !cl_store.threads[0].remote_running) {
            const mcode_turn *tr = &cl_store.threads[0].turns[0];
            for (int bi = 0; bi < tr->block_count; ++bi) {
                if (strstr(mcode_str_cstr(&tr->blocks[bi].text), "Hello from remote Windows worker!")) {
                    got_reply = true;
                }
            }
            if (got_reply) break;
        }
        remote_test_sleep_ms(25);
    }
    CHECK(got_reply);

    /* Remote draft -> create_thread_and_start: thread is created & turn runs only on send */
    {
        mcode_project *rp = &cl_store.projects[0];
        mcode_thread *draft = mcode_store_add_thread(&cl_store, rp, "New thread",
                                                     APP_AGENT_CLAUDE, "", true,
                                                     rp->path, rp->default_branch);
        CHECK(draft != NULL);
        if (draft) {
            draft->is_draft = true;
            snprintf(draft->remote_worker_id, sizeof draft->remote_worker_id, "%s", rp->remote_worker_id);
            snprintf(draft->remote_worker_name, sizeof draft->remote_worker_name, "%s", rp->remote_worker_name);
            draft->remote_thread_id[0] = '\0';
            draft->remote_hydrated = true;

            char draft_id[MCODE_ID_MAX];
            snprintf(draft_id, sizeof draft_id, "%s", draft->id);

            CHECK(mcode_remote_create_thread_and_start(rc, rp, draft, "Draft first message", NULL, 0, NULL, 0));
            char new_sel[MCODE_ID_MAX] = "";
            bool draft_got_reply = false;
            for (int i = 0; i < 200; ++i) {
                char sbuf[MCODE_ID_MAX] = "";
                (void)mcode_remote_poll(rc, &cl_store, NULL, 0, sbuf, sizeof sbuf);
                if (sbuf[0]) {
                    snprintf(new_sel, sizeof new_sel, "%s", sbuf);
                    /* Simulate UI selecting the real thread and discarding the local draft */
                    mcode_store_remove_thread(&cl_store, draft_id);
                    snprintf(cl_store.selected_thread_id, sizeof cl_store.selected_thread_id,
                             "%s", new_sel);
                }
                if (new_sel[0]) {
                    const mcode_thread *nt = mcode_store_find_thread(&cl_store, new_sel);
                    if (nt && nt->turn_count > 0 && !nt->remote_running) {
                        for (int bi = 0; bi < nt->turns[0].block_count; ++bi) {
                            if (strstr(mcode_str_cstr(&nt->turns[0].blocks[bi].text),
                                       "Hello from remote Windows worker!")) {
                                draft_got_reply = true;
                            }
                        }
                        if (draft_got_reply) break;
                    }
                }
                remote_test_sleep_ms(25);
            }
            CHECK(new_sel[0] != '\0');
            CHECK(draft_got_reply);
            const mcode_thread *nt = mcode_store_find_thread(&cl_store, new_sel);
            CHECK(nt != NULL);
            if (nt) {
                CHECK(!nt->is_draft);
                CHECK(strcmp(nt->title, "Draft first message") == 0);
            }
            CHECK(cl_store.thread_count == 2);
        }

        /* Error recovery: a failed create_thread_and_start resets the draft and restores prompt */
        mcode_project bogus_proj = *rp;
        snprintf(bogus_proj.remote_project_id, sizeof bogus_proj.remote_project_id, "missing-proj");
        mcode_thread *err_draft = mcode_store_add_thread(&cl_store, rp, "New thread",
                                                         APP_AGENT_CLAUDE, "", true,
                                                         rp->path, rp->default_branch);
        CHECK(err_draft != NULL);
        if (err_draft) {
            err_draft->is_draft = true;
            err_draft->remote_running = true;
            snprintf(err_draft->remote_worker_id, sizeof err_draft->remote_worker_id, "%s", rp->remote_worker_id);
            err_draft->remote_thread_id[0] = '\0';
            err_draft->remote_hydrated = true;
            char err_did[MCODE_ID_MAX];
            snprintf(err_did, sizeof err_did, "%s", err_draft->id);

            CHECK(mcode_remote_create_thread_and_start(rc, &bogus_proj, err_draft, "Keep my prompt", NULL, 0, NULL, 0));
            mcode_remote_begin_optimistic_turn(err_draft, "Keep my prompt", NULL, 0, NULL);
            CHECK(err_draft->turn_count == 1 && err_draft->turns[0].optimistic && err_draft->remote_running);
            char rem_err[192] = "";
            for (int i = 0; i < 120 && !rem_err[0]; ++i) {
                (void)mcode_remote_poll(rc, &cl_store, rem_err, sizeof rem_err, NULL, 0);
                remote_test_sleep_ms(25);
            }
            CHECK(rem_err[0] != '\0');
            mcode_thread *ed = mcode_store_find_thread(&cl_store, err_did);
            CHECK(ed != NULL);
            if (ed) {
                CHECK(!ed->remote_running);
                CHECK(ed->turn_count == 0);
                CHECK(strcmp(mcode_str_cstr(&ed->composer_draft), "Keep my prompt") == 0);
            }
            mcode_store_remove_thread(&cl_store, err_did);
            CHECK(cl_store.thread_count == 2);
        }

        /* Optimistic turn on an existing remote thread:
         *  - Immediately appends a running optimistic turn before worker responds
         *  - Survives a stale thread.get / state.snapshot before confirmation
         *  - Rolls back cleanly and restores composer_draft when worker returns an error */
        {
            mcode_thread *ot = &cl_store.threads[0];
            int base_turns = ot->turn_count;
            char opt_req[32] = "";
            /* Issue a stale thread.get first, then start an optimistic turn right behind it */
            CHECK(mcode_remote_fetch_thread(rc, ot->remote_worker_id, ot->remote_thread_id));
            CHECK(mcode_remote_start_turn(rc, ot, "Optimistic follow-up", NULL, 0,
                                          opt_req, sizeof opt_req, NULL, 0));
            CHECK(opt_req[0] != '\0');
            mcode_remote_begin_optimistic_turn(ot, "Optimistic follow-up", NULL, 0, opt_req);
            CHECK(ot->turn_count == base_turns + 1);
            CHECK(ot->turns[base_turns].optimistic);
            CHECK(ot->turns[base_turns].running);
            CHECK(ot->remote_running);
            CHECK_STR(mcode_str_cstr(&ot->turns[base_turns].prompt), "Optimistic follow-up");

            bool confirmed_and_done = false;
            for (int i = 0; i < 200; ++i) {
                (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
                ot = &cl_store.threads[0];
                /* Optimistic turn must never vanish even if stale thread.get arrives first */
                CHECK(ot->turn_count >= base_turns + 1);
                if (ot->turn_count == base_turns + 1 && !ot->turns[base_turns].optimistic &&
                    !ot->remote_running) {
                    confirmed_and_done = true;
                    break;
                }
                remote_test_sleep_ms(25);
            }
            CHECK(confirmed_and_done);
            CHECK(ot->remote_pending_turn_req[0] == '\0');

            /* Error rollback on existing remote thread (missing remote_thread_id) */
            char saved_rtid[MCODE_ID_MAX];
            snprintf(saved_rtid, sizeof saved_rtid, "%s", ot->remote_thread_id);
            snprintf(ot->remote_thread_id, sizeof ot->remote_thread_id, "missing-thread-id");
            int before_err_turns = ot->turn_count;
            char err_req[32] = "";
            CHECK(mcode_remote_start_turn(rc, ot, "Restore failed follow-up", NULL, 0,
                                          err_req, sizeof err_req, NULL, 0));
            CHECK(err_req[0] != '\0');
            mcode_remote_begin_optimistic_turn(ot, "Restore failed follow-up", NULL, 0, err_req);
            CHECK(ot->turn_count == before_err_turns + 1);
            CHECK(ot->turns[before_err_turns].optimistic);
            CHECK(ot->remote_running);
            char turn_err[192] = "";
            for (int i = 0; i < 120 && !turn_err[0]; ++i) {
                (void)mcode_remote_poll(rc, &cl_store, turn_err, sizeof turn_err, NULL, 0);
                remote_test_sleep_ms(25);
            }
            ot = &cl_store.threads[0];
            snprintf(ot->remote_thread_id, sizeof ot->remote_thread_id, "%s", saved_rtid);
            CHECK(turn_err[0] != '\0');
            CHECK(!ot->remote_running);
            CHECK(ot->turn_count == before_err_turns);
            CHECK(ot->remote_pending_turn_req[0] == '\0');
            CHECK_STR(mcode_str_cstr(&ot->composer_draft), "Restore failed follow-up");
            mcode_str_clear(&ot->composer_draft);
        }
    }

    /* Creating a second remote project puts it at the top; starting a thread/turn on
     * the lower remote project promotes it back to the top and persists across reconnect. */
    {
        char top_parent[MCODE_PATH_MAX];
        snprintf(top_parent, sizeof top_parent, "%s/remote-order-root", tmp);
        CHECK(mcode_remote_create_project(rc, "win-pc", top_parent, "SecondRemote", true));
        bool second_at_top = false;
        for (int i = 0; i < 120; ++i) {
            (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
            if (cl_store.project_count == 2 &&
                strcmp(cl_store.projects[0].name, "SecondRemote") == 0 &&
                strcmp(cl_store.projects[1].name, "Renamed WinRepo") == 0) {
                second_at_top = true;
                break;
            }
            remote_test_sleep_ms(25);
        }
        CHECK(second_at_top);

        /* Start a turn on an existing thread in the lower project (Renamed WinRepo) */
        CHECK(mcode_remote_start_turn(rc, &cl_store.threads[0], "Promote via turn", NULL, 0, NULL, 0, NULL, 0));
        bool promoted_by_turn = false;
        for (int i = 0; i < 200; ++i) {
            (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
            if (cl_store.project_count == 2 &&
                strcmp(cl_store.projects[0].name, "Renamed WinRepo") == 0 &&
                strcmp(cl_store.projects[1].name, "SecondRemote") == 0 &&
                !cl_store.threads[0].remote_running) {
                promoted_by_turn = true;
                break;
            }
            remote_test_sleep_ms(25);
        }
        CHECK(promoted_by_turn);

        /* Start a brand new thread on the now-lower project (SecondRemote) */
        mcode_project *sec_p = &cl_store.projects[1];
        CHECK_STR(sec_p->name, "SecondRemote");
        mcode_thread *sec_draft = mcode_store_add_thread(&cl_store, sec_p, "New thread",
                                                         APP_AGENT_CLAUDE, "", true,
                                                         sec_p->path, sec_p->default_branch);
        CHECK(sec_draft != NULL);
        if (sec_draft) {
            sec_draft->is_draft = true;
            snprintf(sec_draft->remote_worker_id, sizeof sec_draft->remote_worker_id, "%s",
                     sec_p->remote_worker_id);
            snprintf(sec_draft->remote_worker_name, sizeof sec_draft->remote_worker_name, "%s",
                     sec_p->remote_worker_name);
            sec_draft->remote_thread_id[0] = '\0';
            sec_draft->remote_hydrated = true;
            char sec_draft_id[MCODE_ID_MAX];
            snprintf(sec_draft_id, sizeof sec_draft_id, "%s", sec_draft->id);

            CHECK(mcode_remote_create_thread_and_start(rc, sec_p, sec_draft, "Start on SecondRemote", NULL, 0, NULL, 0));
            char sec_sel[MCODE_ID_MAX] = "";
            bool promoted_by_new_thread = false;
            for (int i = 0; i < 200; ++i) {
                char sbuf[MCODE_ID_MAX] = "";
                (void)mcode_remote_poll(rc, &cl_store, NULL, 0, sbuf, sizeof sbuf);
                if (sbuf[0]) {
                    snprintf(sec_sel, sizeof sec_sel, "%s", sbuf);
                    mcode_store_remove_thread(&cl_store, sec_draft_id);
                }
                if (sec_sel[0]) {
                    const mcode_thread *st_thr = mcode_store_find_thread(&cl_store, sec_sel);
                    if (st_thr && st_thr->turn_count > 0 && !st_thr->remote_running &&
                        cl_store.project_count == 2 &&
                        strcmp(cl_store.projects[0].name, "SecondRemote") == 0 &&
                        strcmp(cl_store.projects[1].name, "Renamed WinRepo") == 0) {
                        promoted_by_new_thread = true;
                        break;
                    }
                }
                remote_test_sleep_ms(25);
            }
            CHECK(promoted_by_new_thread);
        }
    }

    /* Reconnect catch-up: force client disconnect/reconnect and verify projects stay cached while offline
     * and resync cleanly from worker DB without vanishing. */
    if (cl_store.project_count == 2) {
        snprintf(cl_store.projects[1].name, sizeof cl_store.projects[1].name, "Stale Local Name");
    }
    mcode_remote_reconnect(rc);
    bool reconnected = false;
    for (int i = 0; i < 200; ++i) {
        (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
        const mcode_remote_worker *ww = mcode_remote_find_worker(rc, "win-pc");
        CHECK(mcode_remote_worker_count(rc) == 1);
        CHECK(cl_store.project_count == 2);
        CHECK(cl_store.thread_count == 3);
        if (ww && ww->online && ww->state_synced &&
            strcmp(cl_store.projects[1].name, "Renamed WinRepo") == 0) {
            reconnected = true;
            break;
        }
        remote_test_sleep_ms(25);
    }
    CHECK(reconnected);
    if (cl_store.project_count == 2) {
        CHECK_STR(cl_store.projects[0].name, "SecondRemote");
        CHECK_STR(cl_store.projects[1].name, "Renamed WinRepo");
        CHECK(cl_store.projects[1].action_count == 2);
        CHECK_STR(cl_store.projects[1].actions[0].name, "Build");
        CHECK_STR(cl_store.projects[1].actions[1].name, "Lint");
        CHECK_STR(cl_store.projects[1].custom_instructions, "Prefer small diffs.");
    }
#endif

    /* Disabling remote must drop workers and mirrored state immediately on the next poll */
    mcode_remote_configure(rc, false, "", "");
    CHECK(mcode_remote_get_status(rc, NULL, 0) == MCODE_REMOTE_OFF);
    CHECK(mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0));
    CHECK(mcode_remote_worker_count(rc) == 0);
    CHECK(cl_store.project_count == 0);
    CHECK(cl_store.thread_count == 0);

    mcode_remote_destroy(rc);
    mcode_store_free(&cl_store);
    mcode_serve_stop(srv);
    mcode_relay_stop(relay);
}

static bool wait_ws_event(mcode_remote_client *rc, mcode_store *store,
                          mcode_remote_ws_event_kind kind, const char *req_id,
                          mcode_remote_ws_event *out) {
    memset(out, 0, sizeof *out);
    for (int i = 0; i < 200; ++i) {
        (void)mcode_remote_poll(rc, store, NULL, 0, NULL, 0);
        mcode_remote_ws_event ev;
        while (mcode_remote_take_ws_event(rc, &ev)) {
            bool match = (ev.kind == kind) &&
                         (!req_id || !req_id[0] || !ev.req_id[0] ||
                          strcmp(ev.req_id, req_id) == 0);
            if (match) {
                *out = ev;
                return true;
            }
            mcode_remote_ws_event_free(&ev);
        }
        remote_test_sleep_ms(20);
    }
    return false;
}

static void test_remote_workspace_git_and_files(void) {
    char key[80];
    CHECK(mcode_relay_gen_key(key, sizeof key));

    int relay_port = 0;
    char err[256] = "";
    mcode_relay *relay = mcode_relay_start("127.0.0.1", 0, key, false, &relay_port, err, sizeof err);
    CHECK(relay != NULL && relay_port > 0);
    if (!relay) return;

    char tmp[MCODE_PATH_MAX];
    make_temp_dir(tmp, sizeof tmp, "remote_ws");

    char wk_home[MCODE_PATH_MAX], wk_db[MCODE_PATH_MAX], wk_cfg[MCODE_PATH_MAX];
    char bare_dir[MCODE_PATH_MAX], repo_dir[MCODE_PATH_MAX], outside_dir[MCODE_PATH_MAX];
    snprintf(wk_home, sizeof wk_home, "%s/wk_home", tmp);
    snprintf(wk_db, sizeof wk_db, "%s/worker.db", tmp);
    snprintf(wk_cfg, sizeof wk_cfg, "%s/worker-settings.json", tmp);
    snprintf(bare_dir, sizeof bare_dir, "%s/origin.git", tmp);
    snprintf(repo_dir, sizeof repo_dir, "%s/repo", tmp);
    snprintf(outside_dir, sizeof outside_dir, "%s/outside", tmp);
    CHECK(mcode_mkdir_p(wk_home));
    CHECK(mcode_mkdir_p(bare_dir));
    CHECK(mcode_mkdir_p(repo_dir));
    CHECK(mcode_mkdir_p(outside_dir));

    /* Set up a real local bare origin + git repo with tracked, modified, untracked, and ignored files */
    const char *init_bare[] = { "git", "init", "--bare", NULL };
    CHECK(run_git_cmd(bare_dir, init_bare));
    CHECK(mcode_git_init_repo(repo_dir, err, sizeof err));
    const char *set_main[] = { "git", "checkout", "-B", "main", NULL };
    const char *cfg_name[] = { "git", "config", "user.name", "Remote Test", NULL };
    const char *cfg_mail[] = { "git", "config", "user.email", "remote@mcode.local", NULL };
    const char *cfg_rebase[] = { "git", "config", "pull.rebase", "false", NULL };
    const char *add_origin[] = { "git", "remote", "add", "origin", bare_dir, NULL };
    CHECK(run_git_cmd(repo_dir, set_main));
    CHECK(run_git_cmd(repo_dir, cfg_name));
    CHECK(run_git_cmd(repo_dir, cfg_mail));
    CHECK(run_git_cmd(repo_dir, cfg_rebase));
    CHECK(run_git_cmd(repo_dir, add_origin));

    CHECK(mcode_file_write(repo_dir, ".gitignore", "ignored.log\n", 12, err, sizeof err));
    CHECK(mcode_file_write(repo_dir, "README.md", "# Remote Repo\nhello line\n", 25, err, sizeof err));
    CHECK(mcode_dir_create(repo_dir, "src", err, sizeof err));
    CHECK(mcode_file_write(repo_dir, "src/app.c", "int hello(void) { return 1; }\n", 30, err, sizeof err));
    CHECK(mcode_git_commit_all(repo_dir, "initial commit", err, sizeof err));
    const char *push_init[] = { "git", "push", "-u", "origin", "main", NULL };
    CHECK(run_git_cmd(repo_dir, push_init));

    /* Working-tree edits + untracked + ignored + outside secret for boundary tests */
    CHECK(mcode_file_write(repo_dir, "src/app.c", "int hello(void) { return 42; }\n", 31, err, sizeof err));
    CHECK(mcode_file_write(repo_dir, "notes.txt", "todo: remote\n", 13, err, sizeof err));
    CHECK(mcode_file_write(repo_dir, "ignored.log", "noise\n", 6, err, sizeof err));
    CHECK(mcode_file_write(outside_dir, "secret.txt", "TOP-SECRET\n", 11, err, sizeof err));
#ifndef _WIN32
    char link_path[MCODE_PATH_MAX];
    snprintf(link_path, sizeof link_path, "%s/escape_link", repo_dir);
    CHECK(symlink(outside_dir, link_path) == 0);
#endif

    mcode_serve_opts sopts;
    memset(&sopts, 0, sizeof sopts);
    snprintf(sopts.relay_addr, sizeof sopts.relay_addr, "127.0.0.1:%d", relay_port);
    snprintf(sopts.auth_key, sizeof sopts.auth_key, "%s", key);
    snprintf(sopts.worker_name, sizeof sopts.worker_name, "ws-pc");
    snprintf(sopts.worker_id, sizeof sopts.worker_id, "ws-pc");
    snprintf(sopts.settings_path, sizeof sopts.settings_path, "%s", wk_cfg);
    snprintf(sopts.db_path, sizeof sopts.db_path, "%s", wk_db);
    snprintf(sopts.home_override, sizeof sopts.home_override, "%s", wk_home);
    sopts.skip_update_check = true;

    mcode_serve *srv = mcode_serve_start(&sopts, err, sizeof err);
    CHECK(srv != NULL);
    mcode_remote_client *rc = mcode_remote_create();
    CHECK(rc != NULL);
    mcode_remote_configure(rc, true, sopts.relay_addr, key);

    mcode_store cl_store;
    mcode_store_init(&cl_store);

    for (int i = 0; i < 160; ++i) {
        (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
        const mcode_remote_worker *ww = mcode_remote_find_worker(rc, "ws-pc");
        if (ww && ww->online && ww->state_synced) break;
        remote_test_sleep_ms(25);
    }
    CHECK(mcode_remote_worker_count(rc) == 1);
    const mcode_remote_worker *w = mcode_remote_find_worker(rc, "ws-pc");
    CHECK(w != NULL && w->online && w->state_synced && w->supports_workspace_rpc);

    CHECK(mcode_remote_add_project(rc, "ws-pc", repo_dir, "RemoteGitRepo"));
    for (int i = 0; i < 120 && cl_store.project_count == 0; ++i) {
        (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
        remote_test_sleep_ms(25);
    }
    CHECK(cl_store.project_count == 1);
    if (cl_store.project_count == 1) {
        mcode_remote_ws_ref ws;
        memset(&ws, 0, sizeof ws);
        snprintf(ws.worker_id, sizeof ws.worker_id, "ws-pc");
        snprintf(ws.project_id, sizeof ws.project_id, "%s", cl_store.projects[0].remote_project_id);

        /* 1. ws.status + remote file tree hydration */
        char req[64] = "";
        mcode_remote_ws_event ev;
        CHECK(mcode_remote_ws_status(rc, &ws, NULL, 0, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_STATUS, req, &ev));
        CHECK(ev.ok && ev.is_git_repo && ev.sync.valid);
        CHECK_STR(ev.sync.branch, "main");
        CHECK(ev.file_count >= 2);
        CHECK(ev.ignored_count >= 1);
        CHECK(ev.dir_count >= 1);

        mcode_file_tree tree;
        mcode_file_tree_init(&tree);
        mcode_file_tree_refresh_remote(&tree, repo_dir, "ws-pc", ev.is_git_repo,
                                       ev.files, ev.file_count,
                                       ev.ignored_paths, ev.ignored_count,
                                       ev.dirs, ev.dir_count);
        CHECK(tree.is_remote);
        CHECK(mcode_file_tree_find_node(&tree, "README.md") >= 0);
        CHECK(mcode_file_tree_find_node(&tree, "notes.txt") >= 0);
        int src_idx = mcode_file_tree_find_node(&tree, "src");
        CHECK(src_idx >= 0 && tree.nodes[src_idx].is_dir && !tree.nodes[src_idx].children_loaded);
        int ign_idx = mcode_file_tree_find_node(&tree, "ignored.log");
        CHECK(ign_idx >= 0 && tree.nodes[ign_idx].git_ignored);
        mcode_remote_ws_event_free(&ev);

        /* 2. Lazy fs.list_dir for src/ */
        CHECK(mcode_remote_fs_list_dir(rc, &ws, "src", req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_LIST_DIR, req, &ev));
        CHECK(ev.ok && ev.entry_count == 1);
        CHECK(mcode_file_tree_apply_dir(&tree, "src", ev.entries, ev.entry_count));
        CHECK(mcode_file_tree_find_node(&tree, "src/app.c") >= 0);
        mcode_remote_ws_event_free(&ev);
        mcode_file_tree_free(&tree);

        /* 3. fs.read + fs.write + optimistic conflict check + force overwrite */
        CHECK(mcode_remote_fs_read(rc, &ws, "src/app.c", 0, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_FILE_READ, req, &ev));
        CHECK(ev.ok && !ev.is_binary && !ev.truncated && ev.text != NULL);
        CHECK(strstr(ev.text, "return 42;") != NULL);
        int64_t sz0 = ev.file_size, ms0 = ev.mtime_sec, mns0 = ev.mtime_nsec;
        mcode_remote_ws_event_free(&ev);

        const char *v2 = "int hello(void) { return 99; }\n";
        CHECK(mcode_remote_fs_write(rc, &ws, "src/app.c", v2, strlen(v2), false, true,
                                    sz0, ms0, mns0, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_FILE_WRITE, req, &ev));
        CHECK(ev.ok && !ev.conflict);
        int64_t sz1 = ev.file_size, ms1 = ev.mtime_sec, mns1 = ev.mtime_nsec;
        mcode_remote_ws_event_free(&ev);

        /* External modification on worker -> stale save must report conflict */
        const char *ext_v = "int hello(void) { return 12345; }\n";
        CHECK(mcode_file_write(repo_dir, "src/app.c", ext_v, strlen(ext_v), err, sizeof err));
        const char *v3 = "int hello(void) { return 777; }\n";
        CHECK(mcode_remote_fs_write(rc, &ws, "src/app.c", v3, strlen(v3), false, true,
                                    sz1, ms1, mns1, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_FILE_WRITE, req, &ev));
        CHECK(!ev.ok && ev.conflict && !ev.deleted);
        mcode_remote_ws_event_free(&ev);

        /* Force overwrite succeeds */
        CHECK(mcode_remote_fs_write(rc, &ws, "src/app.c", v3, strlen(v3), true, false,
                                    0, 0, 0, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_FILE_WRITE, req, &ev));
        CHECK(ev.ok);
        mcode_remote_ws_event_free(&ev);

        /* 4. fs.mkdir, fs.create, fs.rename, fs.delete */
        CHECK(mcode_remote_fs_create(rc, &ws, "docs", true, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_FS_OP, req, &ev));
        CHECK(ev.ok && strcmp(ev.op, "mkdir") == 0);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_fs_create(rc, &ws, "docs/guide.md", false, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_FS_OP, req, &ev));
        CHECK(ev.ok && strcmp(ev.op, "create") == 0);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_fs_rename(rc, &ws, "docs/guide.md", "docs/manual.md", req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_FS_OP, req, &ev));
        CHECK(ev.ok && strcmp(ev.op, "rename") == 0);
        mcode_remote_ws_event_free(&ev);

        char del_paths[1][512];
        snprintf(del_paths[0], sizeof del_paths[0], "docs");
        CHECK(mcode_remote_fs_delete(rc, &ws, (const char (*)[512])del_paths, 1, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_FS_OP, req, &ev));
        CHECK(ev.ok && ev.deleted_count == 1 && ev.failed_count == 0);
        mcode_remote_ws_event_free(&ev);

        /* 5. fs.list_files, fs.search, fs.replace */
        CHECK(mcode_remote_fs_list_files(rc, &ws, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_LIST_FILES, req, &ev));
        CHECK(ev.ok && ev.path_count >= 3);
        bool saw_app_c = false;
        for (int i = 0; i < ev.path_count; ++i) {
            if (strcmp(ev.paths[i], "src/app.c") == 0) saw_app_c = true;
        }
        CHECK(saw_app_c);
        mcode_remote_ws_event_free(&ev);

        mcode_search_opts sopts_s;
        memset(&sopts_s, 0, sizeof sopts_s);
        CHECK(mcode_remote_fs_search(rc, &ws, "hello", &sopts_s, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_SEARCH, req, &ev));
        CHECK(ev.ok && ev.hit_count >= 2);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_fs_replace(rc, &ws, "777", "888", &sopts_s, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_REPLACE, req, &ev));
        CHECK(ev.ok && ev.replace_res.files_changed == 1 && ev.replace_res.replacements == 1);
        mcode_remote_ws_event_free(&ev);

        /* 6. git.diff, git.commit_ctx, stage/unstage/stage_all/commit + async git.op(PUSH) */
        mcode_diff_file df;
        memset(&df, 0, sizeof df);
        snprintf(df.path, sizeof df.path, "src/app.c");
        snprintf(df.status, sizeof df.status, "M");
        CHECK(mcode_remote_git_diff(rc, &ws, &df, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_DIFF, req, &ev));
        CHECK(ev.ok && ev.old_text && ev.new_text);
        CHECK(strstr(ev.old_text, "return 1;") != NULL);
        CHECK(strstr(ev.new_text, "return 888;") != NULL);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_git_commit_ctx(rc, &ws, false, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_COMMIT_CTX, req, &ev));
        CHECK(ev.ok && ev.context && strstr(ev.context, "src/app.c") != NULL);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_git_action(rc, &ws, "stage", "src/app.c", NULL, NULL,
                                      false, false, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_ACTION, req, &ev));
        CHECK(ev.ok);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_git_action(rc, &ws, "unstage", "src/app.c", NULL, NULL,
                                      false, false, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_ACTION, req, &ev));
        CHECK(ev.ok);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_git_action(rc, &ws, "stage", "src/app.c", NULL, NULL,
                                      false, false, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_ACTION, req, &ev));
        CHECK(ev.ok);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_git_action(rc, &ws, "commit", NULL, "Remote test commit", "",
                                      true, false, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_ACTION, req, &ev));
        CHECK(ev.ok && !ev.started_op);
        mcode_remote_ws_event_free(&ev);

        /* Push to bare origin via async git.op */
        CHECK(mcode_remote_git_op(rc, &ws, MCODE_GIT_OP_PUSH, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_OP_DONE, req, &ev));
        CHECK(ev.ok && ev.op_kind == MCODE_GIT_OP_PUSH);
        mcode_remote_ws_event_free(&ev);

        /* 7. git.tools + git.show_commit + branch create/checkout/delete + stash push/pop + discard */
        CHECK(mcode_remote_git_action(rc, &ws, "branch_create", NULL, "feat-remote", NULL,
                                      false, false, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_ACTION, req, &ev));
        CHECK(ev.ok);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_git_tools(rc, &ws, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_TOOLS, req, &ev));
        CHECK(ev.ok && ev.branch_count >= 2 && ev.commit_count >= 2);
        bool on_feat = false;
        for (int i = 0; i < ev.branch_count; ++i) {
            if (strcmp(ev.branches[i].name, "feat-remote") == 0 && ev.branches[i].is_current) {
                on_feat = true;
            }
        }
        CHECK(on_feat);
        char head_hash[48] = "";
        if (ev.commit_count > 0) snprintf(head_hash, sizeof head_hash, "%s", ev.commits[0].hash);
        mcode_remote_ws_event_free(&ev);

        CHECK(head_hash[0] != '\0');
        CHECK(mcode_remote_git_show_commit(rc, &ws, head_hash, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_SHOW_COMMIT, req, &ev));
        CHECK(ev.ok && ev.patch && strstr(ev.patch, "Remote test commit") != NULL);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_git_action(rc, &ws, "branch_checkout", NULL, "main", NULL,
                                      false, false, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_ACTION, req, &ev));
        CHECK(ev.ok);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_git_action(rc, &ws, "branch_delete", NULL, "feat-remote", NULL,
                                      false, false, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_ACTION, req, &ev));
        CHECK(ev.ok);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_file_write(repo_dir, "README.md", "# Stash Me\n", 11, err, sizeof err));
        CHECK(mcode_remote_git_action(rc, &ws, "stash_push", NULL, "wip remote", NULL,
                                      false, false, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_ACTION, req, &ev));
        CHECK(ev.ok);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_git_action(rc, &ws, "stash_pop", NULL, "stash@{0}", NULL,
                                      false, false, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_ACTION, req, &ev));
        CHECK(ev.ok);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_git_action(rc, &ws, "discard", "README.md", NULL, NULL,
                                      false, false, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_ACTION, req, &ev));
        CHECK(ev.ok);
        mcode_remote_ws_event_free(&ev);

        /* Remote add_to_gitignore appends to .gitignore, untracks staged file, and rejects unsafe paths */
        CHECK(mcode_file_write(repo_dir, "remote_cache.log", "cached\n", 7, err, sizeof err));
        CHECK(mcode_git_stage_file(repo_dir, "remote_cache.log", err, sizeof err));
        CHECK(mcode_remote_git_action(rc, &ws, "add_to_gitignore", "remote_cache.log", NULL, NULL,
                                      false, false, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_ACTION, req, &ev));
        CHECK(ev.ok);
        mcode_remote_ws_event_free(&ev);
        CHECK(mcode_file_stat(repo_dir, "remote_cache.log", NULL, NULL, NULL));
        {
            char *gi = NULL;
            CHECK(mcode_file_read_preview(repo_dir, ".gitignore", &gi, NULL, NULL, NULL, NULL) &&
                  gi && strstr(gi, "/remote_cache.log") != NULL);
            free(gi);
            mcode_diff_file *rem_df = NULL;
            int rem_dc = 0;
            CHECK(mcode_git_list_changes(repo_dir, &rem_df, &rem_dc, NULL, NULL));
            bool found_cached = false;
            for (int i = 0; i < rem_dc; ++i) {
                if (strcmp(rem_df[i].path, "remote_cache.log") == 0) found_cached = true;
            }
            CHECK(!found_cached);
            free(rem_df);
        }
        CHECK(mcode_remote_git_action(rc, &ws, "add_to_gitignore", "../outside/secret.txt", NULL, NULL,
                                      false, false, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_ACTION, req, &ev));
        CHECK(!ev.ok);
        mcode_remote_ws_event_free(&ev);

        /* 8. Trust-boundary & path traversal rejections */
        CHECK(mcode_remote_fs_read(rc, &ws, "../outside/secret.txt", 0, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_FILE_READ, req, &ev));
        CHECK(!ev.ok);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_fs_list_dir(rc, &ws, "..", req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_LIST_DIR, req, &ev));
        CHECK(!ev.ok);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_fs_write(rc, &ws, "/tmp/mcode-bad.txt", "x", 1, true, false,
                                    0, 0, 0, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_FILE_WRITE, req, &ev));
        CHECK(!ev.ok);
        mcode_remote_ws_event_free(&ev);

#ifndef _WIN32
        CHECK(mcode_remote_fs_read(rc, &ws, "escape_link/secret.txt", 0, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_FILE_READ, req, &ev));
        CHECK(!ev.ok);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_fs_list_dir(rc, &ws, "escape_link", req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_LIST_DIR, req, &ev));
        CHECK(!ev.ok);
        mcode_remote_ws_event_free(&ev);
#endif

        CHECK(mcode_remote_git_show_commit(rc, &ws, "--all", req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_SHOW_COMMIT, req, &ev));
        CHECK(!ev.ok);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_git_action(rc, &ws, "worktree_remove", NULL, outside_dir, NULL,
                                      false, false, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_GIT_ACTION, req, &ev));
        CHECK(!ev.ok);
        mcode_remote_ws_event_free(&ev);

        mcode_remote_ws_ref bad_ws = ws;
        snprintf(bad_ws.project_id, sizeof bad_ws.project_id, "missing-proj-id");
        CHECK(mcode_remote_ws_status(rc, &bad_ws, NULL, 0, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_STATUS, req, &ev));
        CHECK(!ev.ok);
        mcode_remote_ws_event_free(&ev);
    }

    mcode_remote_destroy(rc);
    mcode_store_free(&cl_store);
    mcode_serve_stop(srv);
    mcode_relay_stop(relay);
}

static void test_remote_terminal(void) {
    /* 0. Default terminal shell resolution (PowerShell on Windows, default on POSIX) */
    {
        char sh[MCODE_PATH_MAX] = "";
        bool has_ps = mcode_default_terminal_shell(sh, sizeof sh);
#ifdef _WIN32
        CHECK(has_ps && sh[0] != '\0');
        CHECK(strstr(sh, "pwsh") != NULL || strstr(sh, "powershell") != NULL ||
              strstr(sh, "PowerShell") != NULL);
#else
        CHECK(!has_ps && sh[0] == '\0');
#endif
    }

    /* 1. Base64 helper round-trip & trust-boundary checks */
    {
        const uint8_t bin[] = { 0x00, 0x01, 0x7f, 0x80, 0xff, 'A', 'z', '\x1b', '[', '3', '1', 'm' };
        for (size_t n = 0; n <= sizeof bin; ++n) {
            size_t b64_len = 0, dec_len = 0;
            char *b64 = mcode_b64_encode_alloc(bin, n, &b64_len);
            CHECK(b64 != NULL);
            if (b64) {
                uint8_t *dec = mcode_b64_decode_alloc(b64, b64_len, 64, &dec_len);
                CHECK(dec != NULL && dec_len == n);
                if (dec && n > 0) CHECK(memcmp(dec, bin, n) == 0);
                free(dec);
                free(b64);
            }
        }
        size_t dl = 0;
        CHECK(mcode_b64_decode_alloc("abc", 3, 64, &dl) == NULL);       /* bad length */
        CHECK(mcode_b64_decode_alloc("!!!!", 4, 64, &dl) == NULL);      /* bad chars */
        CHECK(mcode_b64_decode_alloc("QUJDRA==", 8, 2, &dl) == NULL);   /* exceeds max_out */
    }

    /* 2. End-to-end relay + worker + client remote PTY lifecycle */
    char key[80];
    CHECK(mcode_relay_gen_key(key, sizeof key));

    int relay_port = 0;
    char err[256] = "";
    mcode_relay *relay = mcode_relay_start("127.0.0.1", 0, key, false, &relay_port, err, sizeof err);
    CHECK(relay != NULL && relay_port > 0);
    if (!relay) return;

    char tmp[MCODE_PATH_MAX];
    make_temp_dir(tmp, sizeof tmp, "remote_term");

    char wk_home[MCODE_PATH_MAX], wk_db[MCODE_PATH_MAX], wk_cfg[MCODE_PATH_MAX], proj_dir[MCODE_PATH_MAX];
    snprintf(wk_home, sizeof wk_home, "%s/wk_home", tmp);
    snprintf(wk_db, sizeof wk_db, "%s/worker.db", tmp);
    snprintf(wk_cfg, sizeof wk_cfg, "%s/worker-settings.json", tmp);
    snprintf(proj_dir, sizeof proj_dir, "%s/proj_alpha", tmp);
    CHECK(mcode_mkdir_p(wk_home));
    CHECK(mcode_mkdir_p(proj_dir));

    mcode_serve_opts sopts;
    memset(&sopts, 0, sizeof sopts);
    snprintf(sopts.relay_addr, sizeof sopts.relay_addr, "127.0.0.1:%d", relay_port);
    snprintf(sopts.auth_key, sizeof sopts.auth_key, "%s", key);
    snprintf(sopts.worker_name, sizeof sopts.worker_name, "term-box");
    snprintf(sopts.worker_id, sizeof sopts.worker_id, "term-box");
    snprintf(sopts.settings_path, sizeof sopts.settings_path, "%s", wk_cfg);
    snprintf(sopts.db_path, sizeof sopts.db_path, "%s", wk_db);
    snprintf(sopts.home_override, sizeof sopts.home_override, "%s", wk_home);
    sopts.skip_update_check = true;

    mcode_serve *srv = mcode_serve_start(&sopts, err, sizeof err);
    CHECK(srv != NULL);
    mcode_remote_client *rc = mcode_remote_create();
    CHECK(rc != NULL);
    mcode_remote_configure(rc, true, sopts.relay_addr, key);

    mcode_store cl_store;
    mcode_store_init(&cl_store);

    for (int i = 0; i < 160; ++i) {
        (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
        const mcode_remote_worker *ww = mcode_remote_find_worker(rc, "term-box");
        if (ww && ww->online && ww->state_synced) break;
        remote_test_sleep_ms(25);
    }
    const mcode_remote_worker *w = mcode_remote_find_worker(rc, "term-box");
    CHECK(w != NULL && w->online && w->state_synced && w->supports_terminal_rpc);

    CHECK(mcode_remote_add_project(rc, "term-box", proj_dir, "AlphaRemote"));
    for (int i = 0; i < 120 && cl_store.project_count == 0; ++i) {
        (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
        remote_test_sleep_ms(25);
    }
    CHECK(cl_store.project_count == 1);
    if (cl_store.project_count == 1) {
        mcode_remote_ws_ref ws;
        memset(&ws, 0, sizeof ws);
        snprintf(ws.worker_id, sizeof ws.worker_id, "term-box");
        snprintf(ws.project_id, sizeof ws.project_id, "%s", cl_store.projects[0].remote_project_id);

        char req[32] = "";
        mcode_remote_ws_event ev;

        /* Invalid project_id is rejected */
        mcode_remote_ws_ref bad_ws = ws;
        snprintf(bad_ws.project_id, sizeof bad_ws.project_id, "no-such-proj");
        CHECK(mcode_remote_term_open(rc, &bad_ws, 80, 24, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_TERM_OPENED, req, &ev));
        CHECK(!ev.ok);
        mcode_remote_ws_event_free(&ev);

        /* Valid term.open -> resize -> input -> output -> exit */
        CHECK(mcode_remote_term_open(rc, &ws, 90, 26, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_TERM_OPENED, req, &ev));
        CHECK(ev.ok && ev.term_id[0] != '\0');
        CHECK(strstr(ev.term_cwd, "proj_alpha") != NULL);
        char tid[32];
        snprintf(tid, sizeof tid, "%s", ev.term_id);
        mcode_remote_ws_event_free(&ev);

        if (tid[0]) {
            CHECK(mcode_remote_term_resize(rc, "term-box", tid, 100, 30));
            mcode_str acc;
            mcode_str_init(&acc);
#ifdef _WIN32
            /* Wait briefly for PowerShell/ConPTY prompt initialization before sending input. */
            for (int wi = 0; wi < 150; ++wi) {
                (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
                while (mcode_remote_take_ws_event(rc, &ev)) {
                    if (ev.kind == MCODE_REM_WS_TERM_OUTPUT &&
                        strcmp(ev.term_id, tid) == 0 && ev.text && ev.text_len > 0) {
                        mcode_str_append(&acc, ev.text, ev.text_len);
                    }
                    mcode_remote_ws_event_free(&ev);
                }
                if (strstr(mcode_str_cstr(&acc), "proj_alpha") != NULL) break;
                remote_test_sleep_ms(20);
            }
            const char *cmd = mcode_default_terminal_shell(NULL, 0)
                ? "echo ('MCODE_REMOTE_'+'TERM_OK_42')\r"
                : "echo MCODE_REMOTE_^TERM_OK_42\r";
#else
            const char *cmd = "printf 'MCODE_REMOTE_TERM_OK_42:%s\\n' \"$PWD\"\r";
#endif
            CHECK(mcode_remote_term_input(rc, "term-box", tid, cmd, strlen(cmd)));

            bool saw_marker = false;
            for (int i = 0; i < 250 && !saw_marker; ++i) {
                (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
                while (mcode_remote_take_ws_event(rc, &ev)) {
                    if (ev.kind == MCODE_REM_WS_TERM_OUTPUT &&
                        strcmp(ev.term_id, tid) == 0 && ev.text && ev.text_len > 0) {
                        mcode_str_append(&acc, ev.text, ev.text_len);
                        const char *sacc = mcode_str_cstr(&acc);
#ifdef _WIN32
                        if (strstr(sacc, "MCODE_REMOTE_TERM_OK_42") != NULL) {
                            saw_marker = true;
                        }
#else
                        if (strstr(sacc, "MCODE_REMOTE_TERM_OK_42:") != NULL &&
                            strstr(sacc, "proj_alpha") != NULL) {
                            saw_marker = true;
                        }
#endif
                    }
                    mcode_remote_ws_event_free(&ev);
                }
                if (!saw_marker) remote_test_sleep_ms(20);
            }
            CHECK(saw_marker);
            mcode_str_free(&acc);

            /* Exit shell with non-zero code -> term.exit reports exit_code */
            const char *exit_cmd = "exit 7\r";
            CHECK(mcode_remote_term_input(rc, "term-box", tid, exit_cmd, strlen(exit_cmd)));
            bool got_exit = false;
            int got_code = -999;
            for (int i = 0; i < 200 && !got_exit; ++i) {
                (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
                while (mcode_remote_take_ws_event(rc, &ev)) {
                    if (ev.kind == MCODE_REM_WS_TERM_EXIT && strcmp(ev.term_id, tid) == 0) {
                        got_exit = true;
                        got_code = ev.term_exit_code;
                    }
                    mcode_remote_ws_event_free(&ev);
                }
                if (!got_exit) remote_test_sleep_ms(20);
            }
            CHECK(got_exit);
            CHECK(got_code == 7);
        }

        /* Open remote terminals never block app updates, and both term.close and disconnect reap PTYs */
        CHECK(mcode_remote_term_open(rc, &ws, 80, 24, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_TERM_OPENED, req, &ev));
        CHECK(ev.ok && ev.term_id[0] != '\0');
        char tid2[32];
        snprintf(tid2, sizeof tid2, "%s", ev.term_id);
        mcode_remote_ws_event_free(&ev);
        if (tid2[0]) {
            CHECK(mcode_remote_term_input(rc, "term-box", tid2, "\r", 1));
            bool opened = false;
            for (int i = 0; i < 80; ++i) {
                if (mcode_serve_active_term_count(srv) == 1) {
                    opened = true;
                    break;
                }
                remote_test_sleep_ms(20);
            }
            CHECK(opened);
            CHECK(mcode_serve_update_busy_reason(srv) == NULL);

            CHECK(mcode_remote_term_close(rc, "term-box", tid2));
            bool cleared = false;
            for (int i = 0; i < 100; ++i) {
                if (mcode_serve_active_term_count(srv) == 0) {
                    cleared = true;
                    break;
                }
                remote_test_sleep_ms(20);
            }
            CHECK(cleared);
        }

        /* Abrupt client disconnect without term.close: relay notifies worker to reap orphaned PTY */
        CHECK(mcode_remote_term_open(rc, &ws, 80, 24, req, sizeof req));
        CHECK(wait_ws_event(rc, &cl_store, MCODE_REM_WS_TERM_OPENED, req, &ev));
        CHECK(ev.ok && ev.term_id[0] != '\0');
        mcode_remote_ws_event_free(&ev);
        {
            bool opened = false;
            for (int i = 0; i < 80; ++i) {
                if (mcode_serve_active_term_count(srv) == 1) {
                    opened = true;
                    break;
                }
                remote_test_sleep_ms(20);
            }
            CHECK(opened);
            CHECK(mcode_serve_update_busy_reason(srv) == NULL);
        }
        mcode_remote_destroy(rc);
        rc = NULL;
        {
            bool reaped = false;
            for (int i = 0; i < 150; ++i) {
                if (mcode_serve_active_term_count(srv) == 0) {
                    reaped = true;
                    break;
                }
                remote_test_sleep_ms(20);
            }
            CHECK(reaped);
        }
    }

    if (rc) mcode_remote_destroy(rc);
    mcode_store_free(&cl_store);
    mcode_serve_stop(srv);
    mcode_relay_stop(relay);
}

static void test_serve_auto_update_cli_and_schedule(void) {
    char *argv_default[] = {
        "/opt/mcode", "--serve", "--relay", "1.2.3.4:7420", "--key-file", "/tmp/worker.key"
    };
    mcode_serve_opts opts;
    bool help = false;
    char err[128] = "";
    CHECK(mcode_serve_parse_cli(6, argv_default, &opts, &help, err, sizeof err));
    CHECK(!help && err[0] == '\0');
    CHECK(!opts.skip_update_check);
    CHECK(opts.relaunch_argc == 6 && opts.relaunch_argv == argv_default);

    char *argv_disabled[] = {
        "/opt/mcode", "--serve", "--relay", "1.2.3.4:7420", "--key", "mcr_abc", "--no-auto-update"
    };
    CHECK(mcode_serve_parse_cli(7, argv_disabled, &opts, &help, err, sizeof err));
    CHECK(!help && err[0] == '\0');
    CHECK(opts.skip_update_check);
    CHECK(opts.relaunch_argc == 7 && opts.relaunch_argv == argv_disabled);

    const int64_t day = 24 * 60 * 60;
    CHECK(mcode_serve_app_update_due(0, 1000000, 10.0, 5.0));
    CHECK(!mcode_serve_app_update_due(0, 1000000, 3.0, 5.0));
    CHECK(!mcode_serve_app_update_due(1000000, 1000000 + 3600, 100.0, 0.0));
    CHECK(mcode_serve_app_update_due(1000000, 1000000 + day, 100.0, 0.0));
    CHECK(!mcode_serve_app_update_due(1000000, 1000000 + day, 100.0, 400.0));
    CHECK(mcode_serve_app_update_due(1000000, 1000000 + day, 400.0, 400.0));
}

static void test_remote_update_all_workers(void) {
    char tmp[MCODE_PATH_MAX];
    make_temp_dir(tmp, sizeof tmp, "remote_upd_all");

    const char *key = "mcr_test_update_all_workers_00000000000000000000000000000001";
    char err[256] = "";
    int port = 0;
    mcode_relay *relay = mcode_relay_start("127.0.0.1", 0, key, false, &port, err, sizeof err);
    CHECK(relay != NULL && port > 0);
    if (!relay) return;

    mcode_serve_opts opts1, opts2;
    memset(&opts1, 0, sizeof opts1);
    snprintf(opts1.relay_addr, sizeof opts1.relay_addr, "127.0.0.1:%d", port);
    snprintf(opts1.auth_key, sizeof opts1.auth_key, "%s", key);
    snprintf(opts1.worker_name, sizeof opts1.worker_name, "win-pc");
    snprintf(opts1.worker_id, sizeof opts1.worker_id, "win-pc");
    snprintf(opts1.settings_path, sizeof opts1.settings_path, "%s/w1-settings.json", tmp);
    snprintf(opts1.db_path, sizeof opts1.db_path, "%s/w1.db", tmp);
    opts1.skip_update_check = true;

    opts2 = opts1;
    snprintf(opts2.worker_name, sizeof opts2.worker_name, "linux-box");
    snprintf(opts2.worker_id, sizeof opts2.worker_id, "linux-box");
    snprintf(opts2.settings_path, sizeof opts2.settings_path, "%s/w2-settings.json", tmp);
    snprintf(opts2.db_path, sizeof opts2.db_path, "%s/w2.db", tmp);

    mcode_serve *srv1 = mcode_serve_start(&opts1, err, sizeof err);
    mcode_serve *srv2 = mcode_serve_start(&opts2, err, sizeof err);
    CHECK(srv1 != NULL && srv2 != NULL);
    if (!srv1 || !srv2) {
        mcode_serve_stop(srv1);
        mcode_serve_stop(srv2);
        mcode_relay_stop(relay);
        return;
    }

    mcode_remote_client *rc = mcode_remote_create();
    CHECK(rc != NULL);
    mcode_remote_configure(rc, true, opts1.relay_addr, key);
    mcode_store cl_store;
    mcode_store_init(&cl_store);

    for (int i = 0; i < 160; ++i) {
        (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
        const mcode_remote_worker *w1 = mcode_remote_find_worker(rc, "win-pc");
        const mcode_remote_worker *w2 = mcode_remote_find_worker(rc, "linux-box");
        if (w1 && w1->state_synced && w2 && w2->state_synced) break;
        remote_test_sleep_ms(25);
    }
    CHECK(mcode_remote_worker_count(rc) == 2);
    const mcode_remote_worker *w1 = mcode_remote_find_worker(rc, "win-pc");
    const mcode_remote_worker *w2 = mcode_remote_find_worker(rc, "linux-box");
    CHECK(w1 && w1->supports_app_update_rpc && strcmp(w1->app_version, APP_VERSION) == 0);
    CHECK(w2 && w2->supports_app_update_rpc && strcmp(w2->app_version, APP_VERSION) == 0);

    /* Trigger Update All Clients -> contacts both hosts and marks both checking optimistically */
    int unsupported = -1, busy = -1;
    int sent = mcode_remote_update_all_workers(rc, &unsupported, &busy);
    CHECK(sent == 2 && unsupported == 0 && busy == 0);
    w1 = mcode_remote_find_worker(rc, "win-pc");
    w2 = mcode_remote_find_worker(rc, "linux-box");
    CHECK(w1 && w1->app_update_state == MCODE_REMOTE_APP_UPDATE_CHECKING);
    CHECK(w2 && w2->app_update_state == MCODE_REMOTE_APP_UPDATE_CHECKING);

    /* Immediate second call skips both while checking */
    sent = mcode_remote_update_all_workers(rc, &unsupported, &busy);
    CHECK(sent == 0 && unsupported == 0 && busy == 2);

    /* Both workers respond cleanly (--no-auto-update) and FIFO notice queue preserves both notices */
    bool got_w1_notice = false, got_w2_notice = false;
    for (int i = 0; i < 120; ++i) {
        (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
        char nbuf[256] = "";
        cui_tone nt = CUI_TONE_INFO;
        while (mcode_remote_take_notice(rc, nbuf, sizeof nbuf, &nt)) {
            if (strstr(nbuf, "win-pc") && strstr(nbuf, "--no-auto-update")) {
                got_w1_notice = true;
                CHECK(nt == CUI_TONE_WARNING);
            }
            if (strstr(nbuf, "linux-box") && strstr(nbuf, "--no-auto-update")) {
                got_w2_notice = true;
                CHECK(nt == CUI_TONE_WARNING);
            }
        }
        w1 = mcode_remote_find_worker(rc, "win-pc");
        w2 = mcode_remote_find_worker(rc, "linux-box");
        if (got_w1_notice && got_w2_notice &&
            w1 && w1->app_update_state == MCODE_REMOTE_APP_UPDATE_ERROR &&
            w2 && w2->app_update_state == MCODE_REMOTE_APP_UPDATE_ERROR) {
            break;
        }
        remote_test_sleep_ms(25);
    }
    CHECK(got_w1_notice && got_w2_notice);
    w1 = mcode_remote_find_worker(rc, "win-pc");
    w2 = mcode_remote_find_worker(rc, "linux-box");
    CHECK(w1 && w1->app_update_state == MCODE_REMOTE_APP_UPDATE_ERROR &&
          strstr(w1->app_update_error, "--no-auto-update") != NULL);
    CHECK(w2 && w2->app_update_state == MCODE_REMOTE_APP_UPDATE_ERROR &&
          strstr(w2->app_update_error, "--no-auto-update") != NULL);

    /* Legacy worker without app_update_rpc is skipped and counted as unsupported */
    {
        mcode_remote_worker *legacy = (mcode_remote_worker *)mcode_remote_find_worker(rc, "linux-box");
        if (legacy) {
            legacy->supports_app_update_rpc = false;
            legacy->app_update_state = MCODE_REMOTE_APP_UPDATE_IDLE;
        }
        sent = mcode_remote_update_all_workers(rc, &unsupported, &busy);
        CHECK(sent == 1 && unsupported == 1 && busy == 0);
    }

    mcode_remote_destroy(rc);
    mcode_store_free(&cl_store);
    mcode_serve_stop(srv1);
    mcode_serve_stop(srv2);
    mcode_relay_stop(relay);
}

static void test_remote_images(void) {
    /* 1. Cross-OS file:// URI parser + magic byte guard */
    char out[MCODE_PATH_MAX] = "";
    CHECK(mcode_image_parse_path_candidate(
        "file:///C:/Users/mustafa/.gemini/brain/id/scratch/selected_bloat.png", out, sizeof out));
    CHECK_STR(out, "C:/Users/mustafa/.gemini/brain/id/scratch/selected_bloat.png");
    CHECK(mcode_image_parse_path_candidate("file:///c%3A/My%20Shot.png#L1", out, sizeof out));
    CHECK_STR(out, "c:/My Shot.png");
    CHECK(mcode_image_parse_path_candidate("file://localhost/C:/a.jpg?v=1", out, sizeof out));
    CHECK_STR(out, "C:/a.jpg");
    CHECK(!mcode_image_parse_path_candidate("https://example.com/a.png", out, sizeof out));
    CHECK(!mcode_image_parse_path_candidate("file:///bad%00.png", out, sizeof out));

    static const uint8_t png1[] = {
        0x89,0x50,0x4E,0x47,0x0D,0x0A,0x1A,0x0A, 0x00,0x00,0x00,0x0D,0x49,0x48,0x44,0x52,
        0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01, 0x08,0x02,0x00,0x00,0x00,0x90,0x77,0x53,
        0xDE,0x00,0x00,0x00,0x0C,0x49,0x44,0x41, 0x54,0x08,0xD7,0x63,0xF8,0xCF,0xC0,0x00,
        0x00,0x03,0x01,0x01,0x00,0x18,0xDD,0x8D, 0xB0,0x00,0x00,0x00,0x00,0x49,0x45,0x4E,
        0x44,0xAE,0x42,0x60,0x82
    };
    CHECK(mcode_image_bytes_have_magic(png1, sizeof png1, "a.png"));
    CHECK(!mcode_image_bytes_have_magic((const uint8_t *)"secret text key", 15, "fake.png"));

    /* 2. Thread JSON roundtrip preserves prompt_images, BLOCK_IMAGE, STEER images */
    mcode_thread src;
    memset(&src, 0, sizeof src);
    snprintf(src.id, sizeof src.id, "t1");
    snprintf(src.project_id, sizeof src.project_id, "p1");
    mcode_turn *tr = mcode_thread_add_turn(&src, "hi");
    CHECK(tr && mcode_image_list_add(&tr->prompt_images, "/r/u.png"));
    mcode_block *ib = tr ? mcode_turn_add_block(tr, MCODE_BLOCK_IMAGE) : NULL;
    if (ib) snprintf(ib->image_path, sizeof ib->image_path, "C:/r/out.png");
    mcode_block *sb = tr ? mcode_turn_add_block(tr, MCODE_BLOCK_STEER) : NULL;
    if (sb) CHECK(mcode_image_list_add(&sb->images, "/r/steer.webp"));
    yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
    yyjson_mut_doc_set_root(mdoc, mcode_remote_json_thread_full(mdoc, &src));
    size_t jlen = 0;
    char *jstr = yyjson_mut_write(mdoc, 0, &jlen);
    yyjson_mut_doc_free(mdoc);
    yyjson_doc *rdoc = jstr ? yyjson_read(jstr, jlen, 0) : NULL;
    CHECK(rdoc != NULL);
    if (rdoc) {
        mcode_thread dst;
        memset(&dst, 0, sizeof dst);
        mcode_remote_apply_thread_full(&dst, yyjson_doc_get_root(rdoc), "w1", "W1");
        CHECK(dst.turn_count == 1 && dst.turns[0].prompt_images.count == 1 &&
              strcmp(dst.turns[0].prompt_images.items[0], "/r/u.png") == 0);
        CHECK(dst.turns[0].block_count == 2 &&
              strcmp(dst.turns[0].blocks[0].image_path, "C:/r/out.png") == 0 &&
              dst.turns[0].blocks[1].images.count == 1);
        mcode_thread_free(&dst);
        yyjson_doc_free(rdoc);
    }
    free(jstr);
    mcode_thread_free(&src);

    /* 3. Live relay + worker fs.read_image (relative, outside-project file://, multi-chunk, reject text) */
    char key[80], err[256] = "";
    CHECK(mcode_relay_gen_key(key, sizeof key));
    int port = 0;
    mcode_relay *relay = mcode_relay_start("127.0.0.1", 0, key, false, &port, err, sizeof err);
    CHECK(relay && port > 0);
    if (!relay) return;

    char tmp[MCODE_PATH_MAX], proj[MCODE_PATH_MAX], ext_png[MCODE_PATH_MAX], big_png[MCODE_PATH_MAX];
    make_temp_dir(tmp, sizeof tmp, "rem_img");
    snprintf(proj, sizeof proj, "%s/repo", tmp);
    snprintf(ext_png, sizeof ext_png, "%s/outside.png", tmp);
    snprintf(big_png, sizeof big_png, "%s/big.png", tmp);
    CHECK(mcode_mkdir_p(proj));
    CHECK(mcode_git_init_repo(proj, err, sizeof err));
    const char *gm[] = { "git", "checkout", "-B", "main", NULL };
    const char *gn[] = { "git", "config", "user.name", "T", NULL };
    const char *ge[] = { "git", "config", "user.email", "t@t", NULL };
    int grc = -1;
    CHECK(mcode_proc_run_capture(gm, proj, false, &grc, NULL, NULL) && grc == 0);
    CHECK(mcode_proc_run_capture(gn, proj, false, &grc, NULL, NULL) && grc == 0);
    CHECK(mcode_proc_run_capture(ge, proj, false, &grc, NULL, NULL) && grc == 0);
    CHECK(mcode_file_write(proj, "fake.png", "not a png", 9, err, sizeof err));
    char rel_png[MCODE_PATH_MAX];
    snprintf(rel_png, sizeof rel_png, "%s/a.png", proj);
    FILE *fp = fopen(rel_png, "wb"); if (fp) { fwrite(png1, 1, sizeof png1, fp); fclose(fp); }
    CHECK(mcode_git_commit_all(proj, "init img", err, sizeof err));
    fp = fopen(ext_png, "wb"); if (fp) { fwrite(png1, 1, sizeof png1, fp); fclose(fp); }
    const size_t big_sz = 1650 * 1024;
    uint8_t *big = calloc(1, big_sz);
    if (big) {
        memcpy(big, png1, sizeof png1);
        for (size_t i = sizeof png1; i < big_sz; ++i) big[i] = (uint8_t)(i & 0xFF);
        fp = fopen(big_png, "wb"); if (fp) { fwrite(big, 1, big_sz, fp); fclose(fp); }
    }

    mcode_serve_opts sopts;
    memset(&sopts, 0, sizeof sopts);
    snprintf(sopts.relay_addr, sizeof sopts.relay_addr, "127.0.0.1:%d", port);
    snprintf(sopts.auth_key, sizeof sopts.auth_key, "%s", key);
    snprintf(sopts.worker_id, sizeof sopts.worker_id, "img-w");
    snprintf(sopts.worker_name, sizeof sopts.worker_name, "ImgW");
    snprintf(sopts.db_path, sizeof sopts.db_path, "%s/w.db", tmp);
    snprintf(sopts.settings_path, sizeof sopts.settings_path, "%s/w.json", tmp);
    sopts.skip_update_check = true;
    mcode_serve *srv = mcode_serve_start(&sopts, err, sizeof err);
    CHECK(srv != NULL);
    if (!srv) { free(big); mcode_relay_stop(relay); return; }

    mcode_store st; mcode_store_init(&st);
    mcode_remote_client *rc = mcode_remote_create();
    mcode_remote_configure(rc, true, sopts.relay_addr, key);
    bool ready = false;
    for (int i = 0; i < 150 && !ready; ++i) {
        (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
        const mcode_remote_worker *w = mcode_remote_find_worker(rc, "img-w");
        if (w && w->online && w->state_synced && w->supports_image_rpc) ready = true;
        else remote_test_sleep_ms(20);
    }
    CHECK(ready);
    CHECK(mcode_remote_add_project(rc, "img-w", proj, "ImgProj"));
    char rpid[MCODE_ID_MAX] = "";
    for (int i = 0; i < 150 && !rpid[0]; ++i) {
        (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
        for (int pi = 0; pi < st.project_count; ++pi)
            if (strcmp(st.projects[pi].name, "ImgProj") == 0)
                snprintf(rpid, sizeof rpid, "%s", st.projects[pi].remote_project_id);
        if (!rpid[0]) remote_test_sleep_ms(20);
    }
    CHECK(rpid[0] != '\0');
    if (rpid[0]) {
        mcode_remote_ws_ref ws = { .worker_id = "img-w" };
        snprintf(ws.project_id, sizeof ws.project_id, "%s", rpid);
        char req[32];
        mcode_remote_ws_event ev;

        CHECK(mcode_remote_fs_read_image(rc, &ws, "a.png", NULL, false, 0, 0, 0, req, sizeof req));
        CHECK(wait_ws_event(rc, &st, MCODE_REM_WS_IMAGE_READ, req, &ev) && ev.ok &&
              ev.text_len == sizeof png1 && memcmp(ev.text, png1, sizeof png1) == 0);
        int64_t gsz = ev.file_size, gms = ev.mtime_sec, gmns = ev.mtime_nsec;
        mcode_remote_ws_event_free(&ev);

        /* Conditional not_modified hit + HEAD git_ref extraction */
        CHECK(mcode_remote_fs_read_image(rc, &ws, "a.png", NULL, true, gsz, gms, gmns, req, sizeof req));
        CHECK(wait_ws_event(rc, &st, MCODE_REM_WS_IMAGE_READ, req, &ev) && ev.ok && ev.not_modified && ev.text_len == 0);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_fs_read_image(rc, &ws, "a.png", "HEAD", false, 0, 0, 0, req, sizeof req));
        CHECK(wait_ws_event(rc, &st, MCODE_REM_WS_IMAGE_READ, req, &ev) && ev.ok &&
              ev.text_len == sizeof png1 && memcmp(ev.text, png1, sizeof png1) == 0);
        mcode_remote_ws_event_free(&ev);

        char uri[MCODE_PATH_MAX + 16];
        snprintf(uri, sizeof uri, "file://%s%s", ext_png[0] == '/' ? "" : "/", ext_png);
        CHECK(mcode_remote_fs_read_image(rc, &ws, uri, NULL, false, 0, 0, 0, req, sizeof req));
        CHECK(wait_ws_event(rc, &st, MCODE_REM_WS_IMAGE_READ, req, &ev) && ev.ok &&
              ev.text_len == sizeof png1 && memcmp(ev.text, png1, sizeof png1) == 0);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_fs_read_image(rc, &ws, "fake.png", NULL, false, 0, 0, 0, req, sizeof req));
        CHECK(wait_ws_event(rc, &st, MCODE_REM_WS_IMAGE_READ, req, &ev) && !ev.ok);
        mcode_remote_ws_event_free(&ev);

        CHECK(mcode_remote_fs_read_image(rc, &ws, "a.png", "--badref", false, 0, 0, 0, req, sizeof req));
        CHECK(wait_ws_event(rc, &st, MCODE_REM_WS_IMAGE_READ, req, &ev) && !ev.ok);
        mcode_remote_ws_event_free(&ev);

        if (big) {
            CHECK(mcode_remote_fs_read_image(rc, &ws, big_png, NULL, false, 0, 0, 0, req, sizeof req));
            uint8_t *got = malloc(big_sz);
            size_t total = 0; int chunks = 0, expect = 0;
            for (int i = 0; i < 200; ++i) {
                (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
                while (mcode_remote_take_ws_event(rc, &ev)) {
                    if (ev.kind == MCODE_REM_WS_IMAGE_READ && strcmp(ev.req_id, req) == 0) {
                        CHECK(ev.ok && ev.chunk_index == chunks);
                        expect = ev.chunk_count;
                        if (got && total + ev.text_len <= big_sz) memcpy(got + total, ev.text, ev.text_len);
                        total += ev.text_len;
                        chunks++;
                    }
                    mcode_remote_ws_event_free(&ev);
                }
                if (expect > 0 && chunks >= expect) break;
                remote_test_sleep_ms(15);
            }
            CHECK(expect == 2 && chunks == 2 && total == big_sz && got && memcmp(got, big, big_sz) == 0);
            free(got);
        }
    }
    free(big);
    mcode_remote_destroy(rc);
    mcode_store_free(&st);
    mcode_serve_stop(srv);
    mcode_relay_stop(relay);
}

static void test_remote_prompt_images(void) {
#ifndef _WIN32
    static const uint8_t png1[] = {
        0x89,0x50,0x4E,0x47,0x0D,0x0A,0x1A,0x0A, 0x00,0x00,0x00,0x0D,0x49,0x48,0x44,0x52,
        0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01, 0x08,0x02,0x00,0x00,0x00,0x90,0x77,0x53,
        0xDE,0x00,0x00,0x00,0x0C,0x49,0x44,0x41, 0x54,0x08,0xD7,0x63,0xF8,0xCF,0xC0,0x00,
        0x00,0x03,0x01,0x01,0x00,0x18,0xDD,0x8D, 0xB0,0x00,0x00,0x00,0x00,0x49,0x45,0x4E,
        0x44,0xAE,0x42,0x60,0x82
    };

    char key[80], err[256] = "";
    CHECK(mcode_relay_gen_key(key, sizeof key));
    int port = 0;
    mcode_relay *relay = mcode_relay_start("127.0.0.1", 0, key, false, &port, err, sizeof err);
    CHECK(relay && port > 0);
    if (!relay) return;

    char tmp[MCODE_PATH_MAX], proj[MCODE_PATH_MAX], client_dir[MCODE_PATH_MAX];
    char wk_dir[MCODE_PATH_MAX], wk_db[MCODE_PATH_MAX], wk_cfg[MCODE_PATH_MAX];
    char stdin_log[MCODE_PATH_MAX], hold_flag[MCODE_PATH_MAX], mock_cli[MCODE_PATH_MAX];
    make_temp_dir(tmp, sizeof tmp, "rem_pimg");
    snprintf(proj, sizeof proj, "%s/repo", tmp);
    snprintf(client_dir, sizeof client_dir, "%s/client_files", tmp);
    snprintf(wk_dir, sizeof wk_dir, "%s/worker_data", tmp);
    snprintf(wk_db, sizeof wk_db, "%s/w.db", wk_dir);
    snprintf(wk_cfg, sizeof wk_cfg, "%s/w.json", wk_dir);
    snprintf(stdin_log, sizeof stdin_log, "%s/claude_stdin.jsonl", tmp);
    snprintf(hold_flag, sizeof hold_flag, "%s/hold_turn", tmp);
    snprintf(mock_cli, sizeof mock_cli, "%s/mock_claude_img.sh", tmp);
    CHECK(mcode_mkdir_p(proj) && mcode_mkdir_p(client_dir) && mcode_mkdir_p(wk_dir));

    /* Client-only local images (pasted screenshot, multi-chunk > 1.5 MiB PNG, fake PNG)
     * plus a remote-only image inside the project directory. */
    char paste_png[MCODE_PATH_MAX], big_png[MCODE_PATH_MAX], bad_png[MCODE_PATH_MAX], proj_png[MCODE_PATH_MAX];
    snprintf(paste_png, sizeof paste_png, "%s/paste_1234abcd.png", client_dir);
    snprintf(big_png, sizeof big_png, "%s/chunked_shot.png", client_dir);
    snprintf(bad_png, sizeof bad_png, "%s/not_image.png", client_dir);
    snprintf(proj_png, sizeof proj_png, "%s/diagram.png", proj);

    FILE *fp = fopen(paste_png, "wb");
    if (fp) { fwrite(png1, 1, sizeof png1, fp); fclose(fp); }
    fp = fopen(proj_png, "wb");
    if (fp) { fwrite(png1, 1, sizeof png1, fp); fclose(fp); }
    fp = fopen(bad_png, "wb");
    if (fp) { fputs("plain text not an image", fp); fclose(fp); }

    const size_t big_sz = 1650 * 1024;
    uint8_t *big = calloc(1, big_sz);
    CHECK(big != NULL);
    if (big) {
        memcpy(big, png1, sizeof png1);
        for (size_t i = sizeof png1; i < big_sz; ++i) big[i] = (uint8_t)((i * 7) & 0xFF);
        fp = fopen(big_png, "wb");
        if (fp) { fwrite(big, 1, big_sz, fp); fclose(fp); }
    }

    /* Mock Claude CLI: logs incoming stream-json user messages from stdin and optionally holds
     * while hold_flag exists so we can exercise live mid-turn steering with attached images. */
    fp = fopen(mock_cli, "wb");
    CHECK(fp != NULL);
    if (fp) {
        fprintf(fp,
                "#!/bin/sh\n"
                "echo '{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"sess-img-1\"}'\n"
                "IFS= read -r line1\n"
                "printf '%%s\\n' \"$line1\" >> '%s'\n"
                "if [ -f '%s' ]; then\n"
                "  IFS= read -r line2\n"
                "  printf '%%s\\n' \"$line2\" >> '%s'\n"
                "fi\n"
                "echo '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"Saw attached image.\"}]}}'\n"
                "echo '{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,\"total_cost_usd\":0.01}'\n",
                stdin_log, hold_flag, stdin_log);
        fclose(fp);
        chmod(mock_cli, 0755);
    }

    {
        app_settings ws;
        memset(&ws, 0, sizeof ws);
        ws.mcode.default_agent = APP_AGENT_CLAUDE;
        snprintf(ws.mcode.claude_bin, sizeof ws.mcode.claude_bin, "%s", mock_cli);
        snprintf(ws.mcode.codex_bin, sizeof ws.mcode.codex_bin, "mcode-nonexistent-codex");
        snprintf(ws.mcode.agy_bin, sizeof ws.mcode.agy_bin, "mcode-nonexistent-agy");
        CHECK(app_settings_save(&ws, wk_cfg));
    }

    mcode_serve_opts sopts;
    memset(&sopts, 0, sizeof sopts);
    snprintf(sopts.relay_addr, sizeof sopts.relay_addr, "127.0.0.1:%d", port);
    snprintf(sopts.auth_key, sizeof sopts.auth_key, "%s", key);
    snprintf(sopts.worker_id, sizeof sopts.worker_id, "pimg-w");
    snprintf(sopts.worker_name, sizeof sopts.worker_name, "PImgW");
    snprintf(sopts.db_path, sizeof sopts.db_path, "%s", wk_db);
    snprintf(sopts.settings_path, sizeof sopts.settings_path, "%s", wk_cfg);
    sopts.skip_update_check = true;
    mcode_serve *srv = mcode_serve_start(&sopts, err, sizeof err);
    CHECK(srv != NULL);
    if (!srv) { free(big); mcode_relay_stop(relay); return; }

    mcode_store st;
    mcode_store_init(&st);
    mcode_remote_client *rc = mcode_remote_create();
    mcode_remote_configure(rc, true, sopts.relay_addr, key);

    bool ready = false;
    for (int i = 0; i < 150 && !ready; ++i) {
        (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
        const mcode_remote_worker *w = mcode_remote_find_worker(rc, "pimg-w");
        if (w && w->online && w->state_synced && w->supports_prompt_image_rpc) ready = true;
        else remote_test_sleep_ms(20);
    }
    CHECK(ready);

    CHECK(mcode_remote_add_project(rc, "pimg-w", proj, "PImgProj"));
    for (int i = 0; i < 150 && st.project_count == 0; ++i) {
        (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
        remote_test_sleep_ms(20);
    }
    CHECK(st.project_count == 1);

    if (st.project_count == 1) {
        mcode_project *rp = &st.projects[0];

        /* 1. Image-only draft thread creation: uploads local paste_*.png, auto-titles "Pasted image",
         * delivers real base64 image to Claude CLI, and can be read back via fs.read_image. */
        mcode_thread *draft = mcode_store_add_thread(&st, rp, "New thread",
                                                     APP_AGENT_CLAUDE, "", true,
                                                     rp->path, rp->default_branch);
        CHECK(draft != NULL);
        char tid[MCODE_ID_MAX] = "";
        if (draft) {
            draft->is_draft = true;
            snprintf(draft->remote_worker_id, sizeof draft->remote_worker_id, "%s", rp->remote_worker_id);
            snprintf(draft->remote_worker_name, sizeof draft->remote_worker_name, "%s", rp->remote_worker_name);
            draft->remote_thread_id[0] = '\0';
            draft->remote_hydrated = true;
            char did[MCODE_ID_MAX];
            snprintf(did, sizeof did, "%s", draft->id);

            const char *imgs1[] = { paste_png };
            char perr[256] = "";
            CHECK(mcode_remote_create_thread_and_start(rc, rp, draft, "", imgs1, 1, perr, sizeof perr));
            bool done1 = false;
            for (int i = 0; i < 200; ++i) {
                char sbuf[MCODE_ID_MAX] = "";
                (void)mcode_remote_poll(rc, &st, NULL, 0, sbuf, sizeof sbuf);
                if (sbuf[0]) {
                    snprintf(tid, sizeof tid, "%s", sbuf);
                    mcode_store_remove_thread(&st, did);
                }
                if (tid[0]) {
                    const mcode_thread *nt = mcode_store_find_thread(&st, tid);
                    if (nt && nt->turn_count == 1 && !nt->remote_running) { done1 = true; break; }
                }
                remote_test_sleep_ms(25);
            }
            CHECK(done1);
            const mcode_thread *nt = mcode_store_find_thread(&st, tid);
            CHECK(nt != NULL);
            if (nt) {
                CHECK_STR(nt->title, "Pasted image");
                CHECK(nt->turn_count == 1 && nt->turns[0].prompt_images.count == 1);
                if (nt->turns[0].prompt_images.count == 1) {
                    const char *wk_img = nt->turns[0].prompt_images.items[0];
                    CHECK(strcmp(wk_img, paste_png) != 0);
                    CHECK(strstr(wk_img, "/pasted_images/paste_") != NULL);
                    /* Verify the worker-saved image can be fetched back by the client UI */
                    mcode_remote_ws_ref ws = { .worker_id = "pimg-w" };
                    snprintf(ws.project_id, sizeof ws.project_id, "%s", rp->remote_project_id);
                    char req[32];
                    mcode_remote_ws_event ev;
                    CHECK(mcode_remote_fs_read_image(rc, &ws, wk_img, NULL, false, 0, 0, 0, req, sizeof req));
                    CHECK(wait_ws_event(rc, &st, MCODE_REM_WS_IMAGE_READ, req, &ev) && ev.ok &&
                          ev.text_len == sizeof png1 && memcmp(ev.text, png1, sizeof png1) == 0);
                    mcode_remote_ws_event_free(&ev);
                }
            }
        }

        /* 2. Text + multi-chunk (>1.5 MiB) local PNG + remote relative path image on turn.start */
        mcode_thread *thr = tid[0] ? mcode_store_find_thread(&st, tid) : NULL;
        CHECK(thr != NULL);
        if (thr && big) {
            const char *imgs2[] = { big_png, "diagram.png" };
            char perr[256] = "";
            CHECK(mcode_remote_start_turn(rc, thr, "Compare both images", imgs2, 2, NULL, 0, perr, sizeof perr));
            bool done2 = false;
            for (int i = 0; i < 250; ++i) {
                (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
                thr = mcode_store_find_thread(&st, tid);
                if (thr && thr->turn_count == 2 && !thr->remote_running) { done2 = true; break; }
                remote_test_sleep_ms(25);
            }
            CHECK(done2);
            if (thr && thr->turn_count == 2) {
                CHECK_STR(mcode_str_cstr(&thr->turns[1].prompt), "Compare both images");
                CHECK(thr->turns[1].prompt_images.count == 2);
                if (thr->turns[1].prompt_images.count == 2) {
                    /* Verify chunked upload wrote byte-exact 1.65 MiB PNG on worker */
                    const char *saved_big = thr->turns[1].prompt_images.items[0];
                    FILE *bf = fopen(saved_big, "rb");
                    CHECK(bf != NULL);
                    if (bf) {
                        uint8_t *rd = malloc(big_sz);
                        size_t rn = rd ? fread(rd, 1, big_sz, bf) : 0;
                        fclose(bf);
                        CHECK(rn == big_sz && memcmp(rd, big, big_sz) == 0);
                        free(rd);
                    }
                    CHECK(strstr(thr->turns[1].prompt_images.items[1], "diagram.png") != NULL);
                }
            }
        }

        /* 3. Live remote steer with an image-only attachment */
        if (thr) {
            FILE *hf = fopen(hold_flag, "wb");
            if (hf) { fputs("hold", hf); fclose(hf); }
            char perr[256] = "";
            CHECK(mcode_remote_start_turn(rc, thr, "Hold for steer", NULL, 0, NULL, 0, perr, sizeof perr));
            bool running3 = false;
            for (int i = 0; i < 150; ++i) {
                (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
                thr = mcode_store_find_thread(&st, tid);
                if (thr && thr->turn_count == 3 && thr->remote_running) { running3 = true; break; }
                remote_test_sleep_ms(20);
            }
            CHECK(running3);
            if (running3) {
                const char *simgs[] = { paste_png };
                CHECK(mcode_remote_steer_turn(rc, thr, "", simgs, 1, NULL, 0, perr, sizeof perr));
                bool done3 = false;
                for (int i = 0; i < 200; ++i) {
                    (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
                    thr = mcode_store_find_thread(&st, tid);
                    if (thr && thr->turn_count == 3 && !thr->remote_running) { done3 = true; break; }
                    remote_test_sleep_ms(25);
                }
                CHECK(done3);
                bool found_steer_img = false;
                if (thr && thr->turn_count == 3) {
                    const mcode_turn *t3 = &thr->turns[2];
                    for (int bi = 0; bi < t3->block_count; ++bi) {
                        if (t3->blocks[bi].kind == MCODE_BLOCK_STEER &&
                            t3->blocks[bi].images.count == 1) {
                            found_steer_img = true;
                        }
                    }
                }
                CHECK(found_steer_img);
            }
            (void)remove(hold_flag);
        }

        /* Verify mock Claude CLI actually received base64 image blocks over stdin */
        {
            FILE *lf = fopen(stdin_log, "rb");
            CHECK(lf != NULL);
            if (lf) {
                fseek(lf, 0, SEEK_END);
                long lsz = ftell(lf);
                fseek(lf, 0, SEEK_SET);
                char *lbuf = (lsz > 0) ? malloc((size_t)lsz + 1) : NULL;
                if (lbuf) {
                    size_t ln = fread(lbuf, 1, (size_t)lsz, lf);
                    lbuf[ln] = '\0';
                    CHECK(strstr(lbuf, "\"type\":\"image\"") != NULL);
                    CHECK(strstr(lbuf, "\"media_type\":\"image/png\"") != NULL);
                    CHECK(strstr(lbuf, "Compare both images") != NULL);
                    free(lbuf);
                }
                fclose(lf);
            }
        }

        /* 4. Validation & error recovery:
         *    - Non-image local file fails cleanly before upload
         *    - Legacy worker without supports_prompt_image_rpc returns clear update error
         *    - Failed image-only draft create restores composer_images on the draft */
        if (thr) {
            const char *bad_imgs[] = { bad_png };
            char verr[256] = "";
            CHECK(!mcode_remote_start_turn(rc, thr, "", bad_imgs, 1, NULL, 0, verr, sizeof verr));
            CHECK(verr[0] != '\0');

            mcode_remote_worker *wmut = (mcode_remote_worker *)mcode_remote_find_worker(rc, "pimg-w");
            CHECK(wmut != NULL);
            if (wmut) {
                wmut->supports_prompt_image_rpc = false;
                verr[0] = '\0';
                const char *ok_imgs[] = { paste_png };
                CHECK(!mcode_remote_start_turn(rc, thr, "", ok_imgs, 1, NULL, 0, verr, sizeof verr));
                CHECK(strstr(verr, "update") != NULL);
                wmut->supports_prompt_image_rpc = true;
            }
        }

        {
            mcode_project bogus = *rp;
            snprintf(bogus.remote_project_id, sizeof bogus.remote_project_id, "missing-img-proj");
            mcode_thread *edraft = mcode_store_add_thread(&st, rp, "New thread",
                                                          APP_AGENT_CLAUDE, "", true,
                                                          rp->path, rp->default_branch);
            CHECK(edraft != NULL);
            if (edraft) {
                edraft->is_draft = true;
                edraft->remote_running = true;
                snprintf(edraft->remote_worker_id, sizeof edraft->remote_worker_id, "%s", rp->remote_worker_id);
                edraft->remote_thread_id[0] = '\0';
                edraft->remote_hydrated = true;
                char edid[MCODE_ID_MAX];
                snprintf(edid, sizeof edid, "%s", edraft->id);
                const char *ok_imgs[] = { paste_png };
                char perr[256] = "";
                CHECK(mcode_remote_create_thread_and_start(rc, &bogus, edraft, "", ok_imgs, 1, perr, sizeof perr));
                char rerr[192] = "";
                for (int i = 0; i < 120 && !rerr[0]; ++i) {
                    (void)mcode_remote_poll(rc, &st, rerr, sizeof rerr, NULL, 0);
                    remote_test_sleep_ms(25);
                }
                CHECK(rerr[0] != '\0');
                mcode_thread *ed = mcode_store_find_thread(&st, edid);
                CHECK(ed != NULL);
                if (ed) {
                    CHECK(!ed->remote_running);
                    CHECK(ed->composer_images.count == 1 && strcmp(ed->composer_images.items[0], paste_png) == 0);
                }
                mcode_store_remove_thread(&st, edid);
            }
        }
    }

    free(big);
    mcode_remote_destroy(rc);
    mcode_store_free(&st);
    mcode_serve_stop(srv);
    mcode_relay_stop(relay);
#endif
}

static void test_remote_queue_and_steer(void) {
    /* 1. Protocol round-trip for queued_msgs, queue_paused, steer_pending & apply_queue=false preservation */
    {
        mcode_thread src;
        memset(&src, 0, sizeof src);
        snprintf(src.id, sizeof src.id, "thr_qproto");
        snprintf(src.project_id, sizeof src.project_id, "prj_qproto");
        snprintf(src.title, sizeof src.title, "Queue proto test");
        src.agent = APP_AGENT_CLAUDE;
        src.queue_paused = true;
        src.steer_pending = true;
        mcode_str_init(&src.pending_steer);
        mcode_image_list_init(&src.pending_steer_images);
        mcode_str_set(&src.pending_steer, "Redirect now");
        CHECK(mcode_image_list_add(&src.pending_steer_images, "/r/steer.png"));
        const char *qimgs[] = { "/r/q1.png" };
        mcode_queued_msg *qm1 = mcode_thread_queue_push_ex(&src, "First queued", qimgs, 1);
        mcode_queued_msg *qm2 = mcode_thread_queue_push_ex(&src, "Second queued", NULL, 0);
        CHECK(qm1 != NULL && qm2 != NULL);
        if (qm1) snprintf(qm1->id, sizeof qm1->id, "qmsg_one");
        if (qm2) snprintf(qm2->id, sizeof qm2->id, "qmsg_two");

        yyjson_mut_doc *mdoc = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *mroot = mcode_remote_json_thread_full(mdoc, &src);
        yyjson_mut_doc_set_root(mdoc, mroot);
        char *json = yyjson_mut_write(mdoc, 0, NULL);
        yyjson_mut_doc_free(mdoc);
        CHECK(json != NULL);

        if (json) {
            yyjson_doc *pdoc = yyjson_read(json, strlen(json), 0);
            CHECK(pdoc != NULL);
            if (pdoc) {
                yyjson_val *root = yyjson_doc_get_root(pdoc);
                mcode_thread dst;
                memset(&dst, 0, sizeof dst);
                mcode_str_init(&dst.pending_steer);
                mcode_image_list_init(&dst.pending_steer_images);
                mcode_queued_msg *opt = mcode_thread_queue_push_ex(&dst, "Optimistic local", NULL, 0);
                CHECK(opt != NULL);

                /* Header-only preserves hydrated queue and records remote_queued_count */
                mcode_remote_apply_thread_header(&dst, root, "wk1", "WinBox");
                CHECK(dst.remote_queued_count == 2);
                CHECK(dst.queued_count == 1);

                /* apply_queue=false preserves optimistic local queue & steer_pending */
                mcode_remote_apply_thread_full_ex(&dst, root, "wk1", "WinBox", false);
                CHECK(dst.queued_count == 1);
                CHECK_STR(mcode_str_cstr(&dst.queued_msgs[0].text), "Optimistic local");
                CHECK(!dst.steer_pending);

                /* apply_queue=true applies worker authoritative queue & pending steer */
                mcode_remote_apply_thread_full_ex(&dst, root, "wk1", "WinBox", true);
                CHECK(dst.queued_count == 2);
                CHECK(dst.remote_queued_count == 2);
                CHECK(dst.queue_paused == true);
                if (dst.queued_count == 2) {
                    CHECK_STR(dst.queued_msgs[0].id, "qmsg_one");
                    CHECK_STR(mcode_str_cstr(&dst.queued_msgs[0].text), "First queued");
                    CHECK(dst.queued_msgs[0].images.count == 1);
                    CHECK_STR(dst.queued_msgs[0].images.items[0], "/r/q1.png");
                    CHECK_STR(dst.queued_msgs[1].id, "qmsg_two");
                    CHECK_STR(mcode_str_cstr(&dst.queued_msgs[1].text), "Second queued");
                }
                CHECK(dst.steer_pending == true);
                CHECK_STR(mcode_str_cstr(&dst.pending_steer), "Redirect now");
                CHECK(dst.pending_steer_images.count == 1);
                CHECK_STR(dst.pending_steer_images.items[0], "/r/steer.png");

                /* Legacy worker snapshot (no queued_msgs / steer_pending keys) leaves local queue intact */
                const char *ljson = "{\"id\":\"thr_qproto\",\"project_id\":\"prj_qproto\",\"title\":\"Legacy\",\"turns\":[]}";
                yyjson_doc *ldoc = yyjson_read(ljson, strlen(ljson), 0);
                CHECK(ldoc != NULL);
                if (ldoc) {
                    mcode_remote_apply_thread_full(&dst, yyjson_doc_get_root(ldoc), "wk1", "WinBox");
                    CHECK(dst.queued_count == 2);
                    CHECK(dst.steer_pending == true);
                    yyjson_doc_free(ldoc);
                }
                mcode_thread_free(&dst);
                yyjson_doc_free(pdoc);
            }
            free(json);
        }
        mcode_thread_free(&src);
    }

#ifndef _WIN32
    /* 2. End-to-end Relay + Worker + Client test for remote queue RPCs, auto-drain, live steer,
     *    interrupting pending steer sync, cancel_steer, stop-pauses-queue, and send_next. */
    char tmp[MCODE_PATH_MAX];
    make_temp_dir(tmp, sizeof tmp, "remote_qsteer");
    char proj[MCODE_PATH_MAX], wk_db[MCODE_PATH_MAX], wk_cfg[MCODE_PATH_MAX];
    char mock_cli[MCODE_PATH_MAX], hold_flag[MCODE_PATH_MAX], appr_flag[MCODE_PATH_MAX];
    snprintf(proj, sizeof proj, "%s/proj", tmp);
    snprintf(wk_db, sizeof wk_db, "%s/worker.db", tmp);
    snprintf(wk_cfg, sizeof wk_cfg, "%s/worker-settings.json", tmp);
    snprintf(mock_cli, sizeof mock_cli, "%s/mock_claude_qs.sh", tmp);
    snprintf(hold_flag, sizeof hold_flag, "%s/hold.flag", tmp);
    snprintf(appr_flag, sizeof appr_flag, "%s/appr.flag", tmp);
    CHECK(mcode_mkdir_p(proj));

    FILE *fp = fopen(mock_cli, "wb");
    CHECK(fp != NULL);
    if (fp) {
        fprintf(fp,
                "#!/bin/sh\n"
                "echo '{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"sess-qs-1\"}'\n"
                "IFS= read -r line1\n"
                "if [ -f '%s' ]; then\n"
                "  echo '{\"type\":\"control_request\",\"request_id\":\"req-qs-1\","
                "\"request\":{\"subtype\":\"can_use_tool\",\"tool_name\":\"Bash\","
                "\"input\":{\"command\":\"echo hi\"}}}'\n"
                "  while [ -f '%s' ]; do sleep 0.02; done\n"
                "  echo '{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false}'\n"
                "  exit 0\n"
                "fi\n"
                "while [ -f '%s' ]; do sleep 0.02; done\n"
                "echo '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"Done.\"}]}}'\n"
                "echo '{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false}'\n",
                appr_flag, appr_flag, hold_flag);
        fclose(fp);
        chmod(mock_cli, 0755);
    }

    char key[80], err[256] = "";
    CHECK(mcode_relay_gen_key(key, sizeof key));
    int port = 0;
    mcode_relay *relay = mcode_relay_start("127.0.0.1", 0, key, false, &port, err, sizeof err);
    CHECK(relay != NULL && port > 0);
    if (!relay) return;

    {
        app_settings ws;
        memset(&ws, 0, sizeof ws);
        ws.mcode.default_agent = APP_AGENT_CLAUDE;
        snprintf(ws.mcode.claude_bin, sizeof ws.mcode.claude_bin, "%s", mock_cli);
        snprintf(ws.mcode.codex_bin, sizeof ws.mcode.codex_bin, "mcode-nonexistent-codex");
        snprintf(ws.mcode.agy_bin, sizeof ws.mcode.agy_bin, "mcode-nonexistent-agy");
        CHECK(app_settings_save(&ws, wk_cfg));
    }

    mcode_serve_opts sopts;
    memset(&sopts, 0, sizeof sopts);
    snprintf(sopts.relay_addr, sizeof sopts.relay_addr, "127.0.0.1:%d", port);
    snprintf(sopts.auth_key, sizeof sopts.auth_key, "%s", key);
    snprintf(sopts.worker_id, sizeof sopts.worker_id, "qs-w");
    snprintf(sopts.worker_name, sizeof sopts.worker_name, "QSW");
    snprintf(sopts.db_path, sizeof sopts.db_path, "%s", wk_db);
    snprintf(sopts.settings_path, sizeof sopts.settings_path, "%s", wk_cfg);
    sopts.skip_update_check = true;
    mcode_serve *srv = mcode_serve_start(&sopts, err, sizeof err);
    CHECK(srv != NULL);
    if (!srv) { mcode_relay_stop(relay); return; }

    mcode_store st;
    mcode_store_init(&st);
    mcode_remote_client *rc = mcode_remote_create();
    mcode_remote_configure(rc, true, sopts.relay_addr, key);

    bool ready = false;
    for (int i = 0; i < 150 && !ready; ++i) {
        (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
        if (mcode_remote_worker_supports_queue(rc, "qs-w")) ready = true;
        else remote_test_sleep_ms(20);
    }
    CHECK(ready);

    CHECK(mcode_remote_add_project(rc, "qs-w", proj, "QSProj"));
    for (int i = 0; i < 150 && st.project_count == 0; ++i) {
        (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
        remote_test_sleep_ms(20);
    }
    CHECK(st.project_count == 1);

    if (st.project_count == 1) {
        mcode_project *rp = &st.projects[0];
        FILE *hf = fopen(hold_flag, "wb");
        if (hf) { fputs("hold", hf); fclose(hf); }

        mcode_thread *draft = mcode_store_add_thread(&st, rp, "New thread",
                                                     APP_AGENT_CLAUDE, "", true,
                                                     rp->path, rp->default_branch);
        CHECK(draft != NULL);
        char tid[MCODE_ID_MAX] = "";
        if (draft) {
            draft->is_draft = true;
            snprintf(draft->remote_worker_id, sizeof draft->remote_worker_id, "%s", rp->remote_worker_id);
            snprintf(draft->remote_worker_name, sizeof draft->remote_worker_name, "%s", rp->remote_worker_name);
            draft->remote_thread_id[0] = '\0';
            draft->remote_hydrated = true;

            char perr[256] = "";
            CHECK(mcode_remote_create_thread_and_start(rc, rp, draft, "Turn 1 held", NULL, 0,
                                                       perr, sizeof perr));
            for (int i = 0; i < 150 && !tid[0]; ++i) {
                char sbuf[MCODE_ID_MAX] = "";
                (void)mcode_remote_poll(rc, &st, NULL, 0, sbuf, sizeof sbuf);
                if (sbuf[0]) {
                    snprintf(tid, sizeof tid, "%s", sbuf);
                    snprintf(st.selected_thread_id, sizeof st.selected_thread_id, "%s", tid);
                } else {
                    remote_test_sleep_ms(20);
                }
            }
        }
        mcode_thread *thr = tid[0] ? mcode_store_find_thread(&st, tid) : NULL;
        CHECK(thr != NULL && thr->remote_running && thr->turn_count == 1);

        if (thr) {
            /* Push 3 queued follow-ups while Turn 1 is held */
            char req[32] = "", perr[256] = "";
            CHECK(mcode_remote_queue_push(rc, thr, "qmsg_1", "Q1", NULL, 0, req, sizeof req, perr, sizeof perr));
            CHECK(mcode_remote_queue_push(rc, thr, "qmsg_2", "Q2", NULL, 0, req, sizeof req, perr, sizeof perr));
            CHECK(mcode_remote_queue_push(rc, thr, "qmsg_3", "Q3", NULL, 0, req, sizeof req, perr, sizeof perr));
            bool got3 = false;
            for (int i = 0; i < 150; ++i) {
                (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
                thr = mcode_store_find_thread(&st, tid);
                if (thr && thr->queued_count == 3) { got3 = true; break; }
                remote_test_sleep_ms(20);
            }
            CHECK(got3);
            if (got3) {
                CHECK_STR(thr->queued_msgs[0].id, "qmsg_1");
                CHECK_STR(mcode_str_cstr(&thr->queued_msgs[0].text), "Q1");
                CHECK_STR(thr->queued_msgs[2].id, "qmsg_3");
            }

            /* Move Q3 up by -1 -> [Q1, Q3, Q2] */
            CHECK(mcode_remote_queue_action(rc, thr, "move", "qmsg_3", -1, false,
                                            req, sizeof req, perr, sizeof perr));
            /* Replace Q2 -> Q2-edited */
            CHECK(mcode_remote_queue_replace(rc, thr, "qmsg_2", "Q2-edited", NULL, 0,
                                             req, sizeof req, perr, sizeof perr));
            /* Remove Q3 -> [Q1, Q2-edited] */
            CHECK(mcode_remote_queue_action(rc, thr, "remove", "qmsg_3", 0, false,
                                            req, sizeof req, perr, sizeof perr));
            bool mutated = false;
            for (int i = 0; i < 150; ++i) {
                (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
                thr = mcode_store_find_thread(&st, tid);
                if (thr && thr->queued_count == 2 &&
                    strcmp(mcode_str_cstr(&thr->queued_msgs[0].text), "Q1") == 0 &&
                    strcmp(mcode_str_cstr(&thr->queued_msgs[1].text), "Q2-edited") == 0) {
                    mutated = true;
                    break;
                }
                remote_test_sleep_ms(20);
            }
            CHECK(mutated);

            /* Steer queued item Q2-edited into active Turn 1 */
            CHECK(mcode_remote_queue_action(rc, thr, "steer", "qmsg_2", 0, false,
                                            req, sizeof req, perr, sizeof perr));
            bool steered_q2 = false;
            for (int i = 0; i < 150; ++i) {
                (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
                thr = mcode_store_find_thread(&st, tid);
                if (thr && thr->queued_count == 1 && thr->turn_count == 1) {
                    const mcode_turn *t1 = &thr->turns[0];
                    for (int bi = 0; bi < t1->block_count; ++bi) {
                        if (t1->blocks[bi].kind == MCODE_BLOCK_STEER &&
                            strcmp(mcode_str_cstr(&t1->blocks[bi].text), "Q2-edited") == 0) {
                            steered_q2 = true;
                            break;
                        }
                    }
                    if (steered_q2) break;
                }
                remote_test_sleep_ms(20);
            }
            CHECK(steered_q2);

            /* Release hold_flag -> Turn 1 finishes AND worker auto-drains Q1 as Turn 2! */
            (void)remove(hold_flag);
            bool auto_drained = false;
            for (int i = 0; i < 250; ++i) {
                (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
                thr = mcode_store_find_thread(&st, tid);
                if (thr && thr->turn_count == 2 && !thr->remote_running && thr->queued_count == 0) {
                    auto_drained = true;
                    break;
                }
                remote_test_sleep_ms(20);
            }
            CHECK(auto_drained);
            if (auto_drained) {
                CHECK_STR(mcode_str_cstr(&thr->turns[1].prompt), "Q1");
            }

            /* 3. Interrupting steer (approval active -> steer_pending synced) + cancel_steer(requeue)
             *    + stop pauses queue + send_next resumes */
            FILE *af = fopen(appr_flag, "wb");
            if (af) { fputs("appr", af); fclose(af); }
            CHECK(mcode_remote_start_turn(rc, thr, "Turn 3 approval", NULL, 0,
                                          req, sizeof req, perr, sizeof perr));
            bool has_appr = false;
            for (int i = 0; i < 200; ++i) {
                (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
                thr = mcode_store_find_thread(&st, tid);
                if (thr && thr->turn_count == 3 && thr->remote_running && thr->pending_approval.active) {
                    has_appr = true;
                    break;
                }
                remote_test_sleep_ms(20);
            }
            CHECK(has_appr);
            if (has_appr) {
                CHECK(mcode_remote_steer_turn(rc, thr, "Redirect after approval", NULL, 0,
                                              req, sizeof req, perr, sizeof perr));
                bool saw_pending_steer = false;
                for (int i = 0; i < 150; ++i) {
                    (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
                    thr = mcode_store_find_thread(&st, tid);
                    if (thr && thr->steer_pending &&
                        strcmp(mcode_str_cstr(&thr->pending_steer), "Redirect after approval") == 0) {
                        saw_pending_steer = true;
                        break;
                    }
                    remote_test_sleep_ms(20);
                }
                CHECK(saw_pending_steer);

                /* Cancel pending steer with requeue=true -> moves to front of queue */
                CHECK(mcode_remote_queue_action(rc, thr, "cancel_steer", NULL, 0, true,
                                                req, sizeof req, perr, sizeof perr));
                bool requeued = false;
                for (int i = 0; i < 150; ++i) {
                    (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
                    thr = mcode_store_find_thread(&st, tid);
                    if (thr && !thr->steer_pending && thr->queued_count == 1 &&
                        strcmp(mcode_str_cstr(&thr->queued_msgs[0].text), "Redirect after approval") == 0) {
                        requeued = true;
                        break;
                    }
                    remote_test_sleep_ms(20);
                }
                CHECK(requeued);

                /* Stop active turn -> queue is paused, does NOT auto-drain */
                CHECK(mcode_remote_stop_turn(rc, thr));
                (void)remove(appr_flag);
                bool stopped_paused = false;
                for (int i = 0; i < 200; ++i) {
                    (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
                    thr = mcode_store_find_thread(&st, tid);
                    if (thr && !thr->remote_running && thr->queue_paused && thr->queued_count == 1) {
                        stopped_paused = true;
                        break;
                    }
                    remote_test_sleep_ms(20);
                }
                CHECK(stopped_paused);
                CHECK(thr && thr->turn_count == 3);

                /* Send next queued -> starts Turn 4 and completes */
                CHECK(mcode_remote_queue_action(rc, thr, "send_next", NULL, 0, false,
                                                req, sizeof req, perr, sizeof perr));
                bool sent_next = false;
                for (int i = 0; i < 200; ++i) {
                    (void)mcode_remote_poll(rc, &st, NULL, 0, NULL, 0);
                    thr = mcode_store_find_thread(&st, tid);
                    if (thr && thr->turn_count == 4 && !thr->remote_running &&
                        thr->queued_count == 0 && !thr->queue_paused) {
                        sent_next = true;
                        break;
                    }
                    remote_test_sleep_ms(20);
                }
                CHECK(sent_next);
                if (sent_next) {
                    CHECK_STR(mcode_str_cstr(&thr->turns[3].prompt), "Redirect after approval");
                }
            }
            (void)remove(appr_flag);
            (void)remove(hold_flag);
        }
    }

    mcode_remote_destroy(rc);
    mcode_store_free(&st);
    mcode_serve_stop(srv);
    mcode_relay_stop(relay);
#endif
}

typedef struct {
    mcode_sock listen_fd;
    int port;
    int target_port;
    mcode_mutex mu;
    bool stop;
    bool reject_new;
    uint64_t conn_seq;
    uint64_t freeze_gen;
    int active_conns;
    mcode_thread_handle accept_thread;
    bool started;
} test_tcp_proxy;

typedef struct {
    test_tcp_proxy *proxy;
    mcode_sock client_fd;
    uint64_t gen;
} test_proxy_conn_arg;

static bool test_proxy_send_all(mcode_sock fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
#ifdef _WIN32
        int n = send((SOCKET)fd, buf + off, (int)(len - off), 0);
#elif defined(MSG_NOSIGNAL)
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
#else
        ssize_t n = send(fd, buf + off, len - off, 0);
#endif
        if (n <= 0) return false;
        off += (size_t)n;
    }
    return true;
}

static void *test_proxy_conn_fn(void *arg) {
    test_proxy_conn_arg *ca = (test_proxy_conn_arg *)arg;
    test_tcp_proxy *p = ca->proxy;
    mcode_sock cfd = ca->client_fd;
    uint64_t my_gen = ca->gen;
    free(ca);

    mcode_sock ufd = mcode_net_connect("127.0.0.1", p->target_port, 2000, NULL, 0);
    if (ufd == MCODE_SOCK_INVALID) {
        mcode_net_close(cfd);
        mcode_mutex_lock(&p->mu);
        p->active_conns--;
        mcode_mutex_unlock(&p->mu);
        return NULL;
    }

    char buf[4096];
    for (;;) {
        mcode_mutex_lock(&p->mu);
        bool stopping = p->stop;
        bool frozen = (my_gen <= p->freeze_gen);
        mcode_mutex_unlock(&p->mu);
        if (stopping) break;
        if (frozen) {
            /* Keep sockets open without forwarding bytes to simulate silent half-open TCP drop */
            remote_test_sleep_ms(25);
            continue;
        }
        struct pollfd pfds[2];
        memset(pfds, 0, sizeof pfds);
#ifdef _WIN32
        pfds[0].fd = (SOCKET)cfd;
        pfds[1].fd = (SOCKET)ufd;
        pfds[0].events = POLLIN;
        pfds[1].events = POLLIN;
        int r = WSAPoll(pfds, 2, 25);
#else
        pfds[0].fd = cfd;
        pfds[1].fd = ufd;
        pfds[0].events = POLLIN;
        pfds[1].events = POLLIN;
        int r = poll(pfds, 2, 25);
#endif
        if (r == 0) continue;
        if (r < 0) break;
        bool failed = false;
        for (int i = 0; i < 2; ++i) {
            if (pfds[i].revents & (POLLERR | POLLNVAL)) { failed = true; break; }
            if (pfds[i].revents & (POLLIN | POLLHUP)) {
                mcode_sock src = (i == 0) ? cfd : ufd;
                mcode_sock dst = (i == 0) ? ufd : cfd;
#ifdef _WIN32
                int n = recv((SOCKET)src, buf, (int)sizeof buf, 0);
#else
                ssize_t n = recv(src, buf, sizeof buf, 0);
#endif
                if (n <= 0 || !test_proxy_send_all(dst, buf, (size_t)n)) {
                    failed = true;
                    break;
                }
            }
        }
        if (failed) break;
    }

    mcode_net_shutdown(cfd);
    mcode_net_shutdown(ufd);
    mcode_net_close(cfd);
    mcode_net_close(ufd);
    mcode_mutex_lock(&p->mu);
    p->active_conns--;
    mcode_mutex_unlock(&p->mu);
    return NULL;
}

static void *test_proxy_accept_fn(void *arg) {
    test_tcp_proxy *p = (test_tcp_proxy *)arg;
    for (;;) {
        mcode_mutex_lock(&p->mu);
        bool stopping = p->stop;
        mcode_mutex_unlock(&p->mu);
        if (stopping) break;

        bool fatal = false;
        mcode_sock cfd = mcode_net_accept(p->listen_fd, 40, &fatal);
        if (cfd == MCODE_SOCK_INVALID) {
            if (fatal) break;
            continue;
        }
        mcode_mutex_lock(&p->mu);
        bool reject = p->stop || p->reject_new;
        uint64_t gen = ++p->conn_seq;
        if (!reject) p->active_conns++;
        mcode_mutex_unlock(&p->mu);
        if (reject) {
            mcode_net_close(cfd);
            continue;
        }
        test_proxy_conn_arg *ca = (test_proxy_conn_arg *)malloc(sizeof *ca);
        if (!ca) {
            mcode_net_close(cfd);
            mcode_mutex_lock(&p->mu);
            p->active_conns--;
            mcode_mutex_unlock(&p->mu);
            continue;
        }
        ca->proxy = p;
        ca->client_fd = cfd;
        ca->gen = gen;
        if (!mcode_thread_create(NULL, test_proxy_conn_fn, ca)) {
            free(ca);
            mcode_net_close(cfd);
            mcode_mutex_lock(&p->mu);
            p->active_conns--;
            mcode_mutex_unlock(&p->mu);
        }
    }
    return NULL;
}

static bool test_proxy_start(test_tcp_proxy *p, int target_port) {
    memset(p, 0, sizeof *p);
    p->target_port = target_port;
    p->listen_fd = mcode_net_listen("127.0.0.1", 0, &p->port, NULL, 0);
    if (p->listen_fd == MCODE_SOCK_INVALID) return false;
    mcode_mutex_init(&p->mu);
    if (!mcode_thread_create(&p->accept_thread, test_proxy_accept_fn, p)) {
        mcode_net_close(p->listen_fd);
        mcode_mutex_destroy(&p->mu);
        return false;
    }
    p->started = true;
    return true;
}

static void test_proxy_freeze_existing(test_tcp_proxy *p) {
    mcode_mutex_lock(&p->mu);
    p->freeze_gen = p->conn_seq;
    mcode_mutex_unlock(&p->mu);
}

static void test_proxy_set_reject_new(test_tcp_proxy *p, bool reject) {
    mcode_mutex_lock(&p->mu);
    p->reject_new = reject;
    mcode_mutex_unlock(&p->mu);
}

static void test_proxy_stop(test_tcp_proxy *p) {
    if (!p || !p->started) return;
    mcode_mutex_lock(&p->mu);
    p->stop = true;
    mcode_mutex_unlock(&p->mu);
    mcode_net_shutdown(p->listen_fd);
    mcode_net_close(p->listen_fd);
    mcode_thread_join(p->accept_thread);
    for (int i = 0; i < 200; ++i) {
        mcode_mutex_lock(&p->mu);
        int left = p->active_conns;
        mcode_mutex_unlock(&p->mu);
        if (left <= 0) break;
        remote_test_sleep_ms(20);
    }
    mcode_mutex_destroy(&p->mu);
    p->started = false;
}

static void test_remote_network_drop_and_auto_reconnect(void) {
    char key[80];
    CHECK(mcode_relay_gen_key(key, sizeof key));

    int relay_port = 0;
    char err[256] = "";
    mcode_relay *relay = mcode_relay_start("127.0.0.1", 0, key, false, &relay_port, err, sizeof err);
    CHECK(relay != NULL && relay_port > 0);
    if (!relay) return;

    test_tcp_proxy cproxy, wproxy;
    CHECK(test_proxy_start(&cproxy, relay_port));
    CHECK(test_proxy_start(&wproxy, relay_port));
    if (!cproxy.started || !wproxy.started) {
        test_proxy_stop(&cproxy);
        test_proxy_stop(&wproxy);
        mcode_relay_stop(relay);
        return;
    }

    char tmp[MCODE_PATH_MAX];
    make_temp_dir(tmp, sizeof tmp, "remote_net_drop");
    char proj_dir[MCODE_PATH_MAX], wk_db[MCODE_PATH_MAX], wk_cfg[MCODE_PATH_MAX];
    snprintf(proj_dir, sizeof proj_dir, "%s/drop_proj", tmp);
    snprintf(wk_db, sizeof wk_db, "%s/worker.db", tmp);
    snprintf(wk_cfg, sizeof wk_cfg, "%s/worker.json", tmp);
    CHECK(mcode_mkdir_p(proj_dir));

    /* Pre-populate worker DB with 1 project and 1 thread containing 2 turns */
    {
        mcode_store seed;
        mcode_store_init(&seed);
        mcode_project *p = mcode_store_add_project(&seed, proj_dir, "DropProj");
        CHECK(p != NULL);
        mcode_thread *t = p ? mcode_store_add_thread(&seed, p, "Persisted Remote Chat",
                                                     APP_AGENT_CODEX, "", false,
                                                     proj_dir, "") : NULL;
        CHECK(t != NULL);
        if (t) {
            mcode_turn *t1 = mcode_thread_add_turn(t, "First prompt");
            if (t1) {
                mcode_block *b = mcode_turn_add_block(t1, MCODE_BLOCK_TEXT);
                if (b) mcode_str_set(&b->text, "First answer");
            }
            mcode_turn *t2 = mcode_thread_add_turn(t, "Second prompt");
            if (t2) {
                mcode_block *b = mcode_turn_add_block(t2, MCODE_BLOCK_TEXT);
                if (b) mcode_str_set(&b->text, "Second answer");
            }
            t->turns_dirty = true;
        }
        CHECK(mcode_store_save(&seed, wk_db));
        mcode_store_free(&seed);
    }

    mcode_serve_opts sopts;
    memset(&sopts, 0, sizeof sopts);
    snprintf(sopts.relay_addr, sizeof sopts.relay_addr, "127.0.0.1:%d", wproxy.port);
    snprintf(sopts.auth_key, sizeof sopts.auth_key, "%s", key);
    snprintf(sopts.worker_name, sizeof sopts.worker_name, "drop-box");
    snprintf(sopts.worker_id, sizeof sopts.worker_id, "drop-box");
    snprintf(sopts.settings_path, sizeof sopts.settings_path, "%s", wk_cfg);
    snprintf(sopts.db_path, sizeof sopts.db_path, "%s", wk_db);
    sopts.skip_update_check = true;
    sopts.keepalive_idle_ms = 250;
    sopts.keepalive_timeout_ms = 250;

    mcode_serve *srv = mcode_serve_start(&sopts, err, sizeof err);
    CHECK(srv != NULL);
    if (!srv) {
        test_proxy_stop(&cproxy);
        test_proxy_stop(&wproxy);
        mcode_relay_stop(relay);
        return;
    }

    mcode_store cl_store;
    mcode_store_init(&cl_store);
    mcode_remote_client *rc = mcode_remote_create();
    CHECK(rc != NULL);
    mcode_remote_set_keepalive_ms(rc, 250, 250);
    char caddr[64];
    snprintf(caddr, sizeof caddr, "127.0.0.1:%d", cproxy.port);
    mcode_remote_configure(rc, true, caddr, key);

    bool initial_synced = false;
    for (int i = 0; i < 160; ++i) {
        (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
        const mcode_remote_worker *w = mcode_remote_find_worker(rc, "drop-box");
        if (w && w->state_synced && cl_store.project_count == 1 && cl_store.thread_count == 1) {
            initial_synced = true;
            break;
        }
        remote_test_sleep_ms(25);
    }
    CHECK(initial_synced);
    if (cl_store.thread_count == 1) {
        CHECK(!cl_store.threads[0].remote_hydrated);
        CHECK(!cl_store.threads[0].turns_loaded);
        CHECK(cl_store.threads[0].stored_turn_count == 2);
        /* Local DB ensure_turns_loaded must NOT falsely mark unhydrated remote thread as loaded */
        CHECK(!mcode_store_ensure_turns_loaded(&cl_store, &cl_store.threads[0]));
        CHECK(!cl_store.threads[0].turns_loaded);
    }

    /* 1. Client silent half-open TCP blackhole while user opens an unhydrated remote thread:
     *    Client must detect the dead link via ping/pong timeout, keep the worker & mirrors visible as offline,
     *    preserve selection, refuse sends cleanly while offline, auto-reconnect once network is live,
     *    and hydrate all 2 turns automatically. */
    if (cl_store.thread_count == 1) {
        char target_tid[MCODE_ID_MAX];
        snprintf(target_tid, sizeof target_tid, "%s", cl_store.threads[0].id);
        snprintf(cl_store.selected_thread_id, sizeof cl_store.selected_thread_id, "%s", target_tid);
        mcode_thread_set_composer_draft(&cl_store.threads[0],
                                        "Unsent draft preserved across drop");

        test_proxy_set_reject_new(&cproxy, true);
        test_proxy_freeze_existing(&cproxy);

        /* Send thread.get into the dead half-open socket (buffers locally, returns true) */
        (void)mcode_remote_fetch_thread(rc, cl_store.threads[0].remote_worker_id,
                                        cl_store.threads[0].remote_thread_id);
        cl_store.threads[0].remote_hydrating = true;
        cl_store.threads[0].remote_hydrate_req_mono = mcode_now_mono();

        bool saw_disconnect = false;
        bool recovered_and_hydrated = false;
        for (int i = 0; i < 240; ++i) {
            char sel_out[MCODE_ID_MAX] = "";
            (void)mcode_remote_poll(rc, &cl_store, NULL, 0, sel_out, sizeof sel_out);
            if (sel_out[0]) {
                snprintf(cl_store.selected_thread_id, sizeof cl_store.selected_thread_id, "%s", sel_out);
            }
            const mcode_remote_worker *w = mcode_remote_find_worker(rc, "drop-box");
            if (!saw_disconnect && w && !w->online) {
                saw_disconnect = true;
                /* Mirrors, selection, and composer draft must stay intact during disconnect */
                CHECK(mcode_remote_worker_count(rc) == 1);
                CHECK(cl_store.project_count == 1);
                CHECK(cl_store.thread_count == 1);
                CHECK_STR(cl_store.selected_thread_id, target_tid);
                CHECK_STR(mcode_str_cstr(&cl_store.threads[0].composer_draft), "Unsent draft preserved across drop");

                /* Verify grace -> reconnecting -> offline transitions & offline send guard */
                mcode_remote_set_offline_grace_ms(rc, 60000, 120000);
                CHECK(mcode_remote_worker_link(rc, w) == MCODE_WORKER_LINK_GRACE);
                mcode_remote_set_offline_grace_ms(rc, -1, 60000);
                CHECK(mcode_remote_worker_link(rc, w) == MCODE_WORKER_LINK_RECONNECTING);
                char send_err[160] = "";
                CHECK(!mcode_remote_start_turn(rc, &cl_store.threads[0], "Too early", NULL, 0,
                                               NULL, 0, send_err, sizeof send_err));
                CHECK(strstr(send_err, "reconnecting") != NULL);
                mcode_remote_set_offline_grace_ms(rc, -1, -1);
                CHECK(mcode_remote_worker_link(rc, w) == MCODE_WORKER_LINK_OFFLINE);
                send_err[0] = '\0';
                CHECK(!mcode_remote_start_turn(rc, &cl_store.threads[0], "Still offline", NULL, 0,
                                               NULL, 0, send_err, sizeof send_err));
                CHECK(strstr(send_err, "offline") != NULL);
                mcode_remote_set_offline_grace_ms(rc, 0, 0);

                /* Bring network back live after client detected the drop */
                test_proxy_set_reject_new(&cproxy, false);
            }
            if (saw_disconnect && w && w->online && w->state_synced && cl_store.project_count == 1) {
                mcode_thread *t = mcode_store_find_thread(&cl_store, target_tid);
                if (t && strcmp(cl_store.selected_thread_id, target_tid) == 0 &&
                    t->remote_hydrated && !t->remote_stale && t->turn_count == 2) {
                    CHECK_STR(mcode_str_cstr(&t->composer_draft), "Unsent draft preserved across drop");
                    recovered_and_hydrated = true;
                    break;
                }
            }
            remote_test_sleep_ms(25);
        }
        test_proxy_set_reject_new(&cproxy, false);
        CHECK(saw_disconnect);
        CHECK(recovered_and_hydrated);
    }

    /* 2. Worker silent half-open TCP blackhole while client stays connected to relay:
     *    Cached hydrated turns & draft stay visible across the worker drop, then stale refresh catches up. */
    if (cl_store.thread_count == 1) {
        mcode_thread *t = &cl_store.threads[0];
        char target_tid[MCODE_ID_MAX];
        snprintf(target_tid, sizeof target_tid, "%s", t->id);
        CHECK(t->remote_hydrated && t->turn_count == 2);

        test_proxy_set_reject_new(&wproxy, true);
        test_proxy_freeze_existing(&wproxy);
        bool saw_worker_drop = false;
        bool worker_rehydrated = false;
        for (int i = 0; i < 240; ++i) {
            char sel_out[MCODE_ID_MAX] = "";
            (void)mcode_remote_poll(rc, &cl_store, NULL, 0, sel_out, sizeof sel_out);
            if (sel_out[0]) {
                snprintf(cl_store.selected_thread_id, sizeof cl_store.selected_thread_id, "%s", sel_out);
            }
            mcode_thread *cur = mcode_store_find_thread(&cl_store, target_tid);
            CHECK(cur != NULL && cur->turn_count == 2);
            if (!saw_worker_drop && !mcode_serve_is_connected(srv)) {
                saw_worker_drop = true;
                test_proxy_set_reject_new(&wproxy, false);
            }
            const mcode_remote_worker *w = mcode_remote_find_worker(rc, "drop-box");
            if (saw_worker_drop && mcode_serve_is_connected(srv) &&
                w && w->online && w->state_synced &&
                cur && cur->remote_hydrated && !cur->remote_stale && cur->turn_count == 2) {
                CHECK_STR(mcode_str_cstr(&cur->composer_draft), "Unsent draft preserved across drop");
                worker_rehydrated = true;
                break;
            }
            remote_test_sleep_ms(25);
        }
        test_proxy_set_reject_new(&wproxy, false);
        CHECK(saw_worker_drop);
        CHECK(worker_rehydrated);
    }

    /* 3. Full relay outage (MCODE_REMOTE_ERROR) -> mirrors stay intact -> relay returns -> auto-reconnect */
    {
        mcode_relay_stop(relay);
        relay = NULL;

        bool saw_error = false;
        for (int i = 0; i < 160; ++i) {
            (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
            const mcode_remote_worker *w = mcode_remote_find_worker(rc, "drop-box");
            if (mcode_remote_get_status(rc, NULL, 0) == MCODE_REMOTE_ERROR &&
                w && !w->online &&
                cl_store.project_count == 1 && cl_store.thread_count == 1) {
                saw_error = true;
                break;
            }
            remote_test_sleep_ms(25);
        }
        CHECK(saw_error);

        int restarted_port = 0;
        relay = mcode_relay_start("127.0.0.1", relay_port, key, false, &restarted_port, err, sizeof err);
        CHECK(relay != NULL && restarted_port == relay_port);
        bool auto_recovered = false;
        for (int i = 0; i < 320; ++i) {
            char sel_out[MCODE_ID_MAX] = "";
            (void)mcode_remote_poll(rc, &cl_store, NULL, 0, sel_out, sizeof sel_out);
            if (sel_out[0]) {
                snprintf(cl_store.selected_thread_id, sizeof cl_store.selected_thread_id, "%s", sel_out);
            }
            const mcode_remote_worker *w = mcode_remote_find_worker(rc, "drop-box");
            if (w && w->online && w->state_synced &&
                cl_store.project_count == 1 && cl_store.thread_count == 1) {
                auto_recovered = true;
                break;
            }
            remote_test_sleep_ms(25);
        }
        CHECK(auto_recovered);
    }

    /* 4. Explicit dismissal: online worker cannot be dismissed; offline worker dismisses cleanly */
    {
        CHECK(!mcode_remote_dismiss_worker(rc, &cl_store, "drop-box"));
        mcode_serve_stop(srv);
        srv = NULL;
        bool saw_offline = false;
        for (int i = 0; i < 160; ++i) {
            (void)mcode_remote_poll(rc, &cl_store, NULL, 0, NULL, 0);
            const mcode_remote_worker *w = mcode_remote_find_worker(rc, "drop-box");
            if (w && !w->online) {
                saw_offline = true;
                break;
            }
            remote_test_sleep_ms(25);
        }
        CHECK(saw_offline);
        CHECK(cl_store.project_count == 1 && cl_store.thread_count == 1);
        CHECK(mcode_remote_dismiss_worker(rc, &cl_store, "drop-box"));
        CHECK(mcode_remote_worker_count(rc) == 0);
        CHECK(cl_store.project_count == 0);
        CHECK(cl_store.thread_count == 0);
    }

    mcode_remote_destroy(rc);
    mcode_store_free(&cl_store);
    if (srv) mcode_serve_stop(srv);
    test_proxy_stop(&cproxy);
    test_proxy_stop(&wproxy);
    if (relay) mcode_relay_stop(relay);
}

static void write_le32_bytes(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v & 0xFFu);
    p[1] = (unsigned char)((v >> 8) & 0xFFu);
    p[2] = (unsigned char)((v >> 16) & 0xFFu);
    p[3] = (unsigned char)((v >> 24) & 0xFFu);
}

static void android_test_setenv(const char *k, const char *v) {
#ifdef _WIN32
    _putenv_s(k, v ? v : "");
#else
    if (v) setenv(k, v, 1);
    else unsetenv(k);
#endif
}

static void android_test_write_file(const char *dir, const char *name, const char *content) {
    CHECK(mcode_mkdir_p(dir));
    char full[MCODE_PATH_MAX];
    snprintf(full, sizeof full, "%s/%s", dir, name);
    FILE *f = fopen(full, "wb");
    CHECK(f != NULL);
    if (f) {
        size_t n = strlen(content);
        if (n > 0) (void)fwrite(content, 1, n, f);
        fclose(f);
    }
}

static void write_le16_bytes(unsigned char *p, uint16_t v) {
    p[0] = (unsigned char)(v & 0xFFu);
    p[1] = (unsigned char)((v >> 8) & 0xFFu);
}

static uint32_t test_zip_crc32(const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return ~crc;
}

typedef struct {
    const char *name;
    const void *data;
    size_t len;
} test_zip_entry;

static bool write_test_zip(const char *path, const test_zip_entry *entries, int count) {
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    uint32_t offsets[16];
    uint32_t crcs[16];
    if (count > 16) { fclose(f); return false; }

    uint32_t pos = 0;
    for (int i = 0; i < count; ++i) {
        size_t nlen = strlen(entries[i].name);
        size_t dlen = entries[i].len;
        uint32_t crc = test_zip_crc32(entries[i].data, dlen);
        offsets[i] = pos;
        crcs[i] = crc;
        unsigned char lh[30];
        memset(lh, 0, sizeof lh);
        write_le32_bytes(lh + 0, 0x04034b50u);
        write_le16_bytes(lh + 4, 20u);
        write_le32_bytes(lh + 14, crc);
        write_le32_bytes(lh + 18, (uint32_t)dlen);
        write_le32_bytes(lh + 22, (uint32_t)dlen);
        write_le16_bytes(lh + 26, (uint16_t)nlen);
        if (fwrite(lh, 1, sizeof lh, f) != sizeof lh ||
            fwrite(entries[i].name, 1, nlen, f) != nlen ||
            (dlen > 0 && fwrite(entries[i].data, 1, dlen, f) != dlen)) {
            fclose(f);
            return false;
        }
        pos += (uint32_t)(sizeof lh + nlen + dlen);
    }

    uint32_t cd_off = pos;
    uint32_t cd_sz = 0;
    for (int i = 0; i < count; ++i) {
        size_t nlen = strlen(entries[i].name);
        size_t dlen = entries[i].len;
        unsigned char cd[46];
        memset(cd, 0, sizeof cd);
        write_le32_bytes(cd + 0, 0x02014b50u);
        write_le16_bytes(cd + 4, 20u);
        write_le16_bytes(cd + 6, 20u);
        write_le32_bytes(cd + 16, crcs[i]);
        write_le32_bytes(cd + 20, (uint32_t)dlen);
        write_le32_bytes(cd + 24, (uint32_t)dlen);
        write_le16_bytes(cd + 28, (uint16_t)nlen);
        write_le32_bytes(cd + 42, offsets[i]);
        if (fwrite(cd, 1, sizeof cd, f) != sizeof cd ||
            fwrite(entries[i].name, 1, nlen, f) != nlen) {
            fclose(f);
            return false;
        }
        cd_sz += (uint32_t)(sizeof cd + nlen);
    }

    unsigned char eocd[22];
    memset(eocd, 0, sizeof eocd);
    write_le32_bytes(eocd + 0, 0x06054b50u);
    write_le16_bytes(eocd + 8, (uint16_t)count);
    write_le16_bytes(eocd + 10, (uint16_t)count);
    write_le32_bytes(eocd + 12, cd_sz);
    write_le32_bytes(eocd + 16, cd_off);
    bool ok = (fwrite(eocd, 1, sizeof eocd, f) == sizeof eocd);
    if (fclose(f) != 0) ok = false;
    return ok;
}

static void test_android_emulator(void) {
    /* 0. Package path extension helper (.apk / .xapk, case-insensitive) */
    CHECK(mcode_android_is_package_path("app-debug.apk"));
    CHECK(mcode_android_is_package_path("/Users/dev/Build/MyApp.APK"));
    CHECK(mcode_android_is_package_path("C:\\Downloads\\game-bundle.xapk"));
    CHECK(mcode_android_is_package_path("bundle.XAPK"));
    CHECK(!mcode_android_is_package_path(".apk"));
    CHECK(!mcode_android_is_package_path(".xapk"));
    CHECK(!mcode_android_is_package_path("app.apk.zip"));
    CHECK(!mcode_android_is_package_path("notes.txt"));
    CHECK(!mcode_android_is_package_path(""));
    CHECK(!mcode_android_is_package_path(NULL));

    /* 0b. Media path classification & Android shared storage folder mapping */
    CHECK(mcode_android_media_kind_for_path("photo.png") == MCODE_ANDROID_MEDIA_IMAGE);
    CHECK(mcode_android_media_kind_for_path("/Users/dev/My Pic.JPEG") == MCODE_ANDROID_MEDIA_IMAGE);
    CHECK(mcode_android_media_kind_for_path("C:\\Media\\anim.webp") == MCODE_ANDROID_MEDIA_IMAGE);
    CHECK(mcode_android_media_kind_for_path("shot.HEIC") == MCODE_ANDROID_MEDIA_IMAGE);
    CHECK(mcode_android_media_kind_for_path("demo.mp4") == MCODE_ANDROID_MEDIA_VIDEO);
    CHECK(mcode_android_media_kind_for_path("/Movies/Test.MOV") == MCODE_ANDROID_MEDIA_VIDEO);
    CHECK(mcode_android_media_kind_for_path("C:\\vid\\clip.mkv") == MCODE_ANDROID_MEDIA_VIDEO);
    CHECK(mcode_android_media_kind_for_path("track.mp3") == MCODE_ANDROID_MEDIA_AUDIO);
    CHECK(mcode_android_media_kind_for_path("/Music/Voice.M4A") == MCODE_ANDROID_MEDIA_AUDIO);
    CHECK(mcode_android_media_kind_for_path("C:\\snd\\song.FLAC") == MCODE_ANDROID_MEDIA_AUDIO);
    CHECK(mcode_android_media_kind_for_path("clip.opus") == MCODE_ANDROID_MEDIA_AUDIO);
    CHECK(mcode_android_media_kind_for_path(".png") == MCODE_ANDROID_MEDIA_NONE);
    CHECK(mcode_android_media_kind_for_path(".mp4") == MCODE_ANDROID_MEDIA_NONE);
    CHECK(mcode_android_media_kind_for_path(".mp3") == MCODE_ANDROID_MEDIA_NONE);
    CHECK(mcode_android_media_kind_for_path("app.apk") == MCODE_ANDROID_MEDIA_NONE);
    CHECK(mcode_android_media_kind_for_path("bundle.xapk") == MCODE_ANDROID_MEDIA_NONE);
    CHECK(mcode_android_media_kind_for_path("notes.txt") == MCODE_ANDROID_MEDIA_NONE);
    CHECK(mcode_android_media_kind_for_path("photo.png.bak") == MCODE_ANDROID_MEDIA_NONE);
    CHECK(mcode_android_media_kind_for_path("") == MCODE_ANDROID_MEDIA_NONE);
    CHECK(mcode_android_media_kind_for_path(NULL) == MCODE_ANDROID_MEDIA_NONE);
    CHECK_STR(mcode_android_media_target_dir(MCODE_ANDROID_MEDIA_IMAGE), "/sdcard/Pictures");
    CHECK_STR(mcode_android_media_target_dir(MCODE_ANDROID_MEDIA_VIDEO), "/sdcard/Movies");
    CHECK_STR(mcode_android_media_target_dir(MCODE_ANDROID_MEDIA_AUDIO), "/sdcard/Music");
    CHECK(mcode_android_media_target_dir(MCODE_ANDROID_MEDIA_NONE) == NULL);

    /* 0c. Android project kind detection, app ID extraction, and debug run command builder */
    {
        char root[MCODE_PATH_MAX];
        make_temp_dir(root, sizeof root, "anproj");
        char d[MCODE_PATH_MAX];
        char app_id[256];
        char cmd[2048];

        CHECK(!mcode_android_is_project_dir(NULL));
        CHECK(!mcode_android_is_project_dir(""));
        CHECK(mcode_android_detect_project(NULL) == MCODE_ANDROID_PROJ_NONE);
        snprintf(d, sizeof d, "%s/missing", root);
        CHECK(!mcode_android_is_project_dir(d));

        /* Empty dir -> NONE */
        snprintf(d, sizeof d, "%s/empty", root);
        CHECK(mcode_mkdir_p(d));
        CHECK(mcode_android_detect_project(d) == MCODE_ANDROID_PROJ_NONE);

        /* Directory named AndroidManifest.xml (not a file) -> NONE */
        snprintf(d, sizeof d, "%s/dirmanifest/AndroidManifest.xml", root);
        CHECK(mcode_mkdir_p(d));
        snprintf(d, sizeof d, "%s/dirmanifest", root);
        CHECK(mcode_android_detect_project(d) == MCODE_ANDROID_PROJ_NONE);

        /* Classic Android Studio app (+ Kotlin DSL applicationId + debug suffix + wrapper) */
        snprintf(d, sizeof d, "%s/classic/app/src/main", root);
        android_test_write_file(d, "AndroidManifest.xml", "<manifest/>");
        snprintf(d, sizeof d, "%s/classic/app", root);
        android_test_write_file(d, "build.gradle.kts",
                                "// applicationId = \"com.wrong.commented\"\n"
                                "android {\n"
                                "  defaultConfig {\n"
                                "    testApplicationId = \"com.wrong.test\"\n"
                                "    applicationId = \"com.example.classic\"\n"
                                "  }\n"
                                "  buildTypes {\n"
                                "    debug { applicationIdSuffix = \".debug\" }\n"
                                "  }\n"
                                "}\n");
        snprintf(d, sizeof d, "%s/classic", root);
        android_test_write_file(d, "gradlew", "#!/bin/sh\n");
        android_test_write_file(d, "gradlew.bat", "@echo off\r\n");
        CHECK(mcode_android_detect_project(d) == MCODE_ANDROID_PROJ_GRADLE);
        CHECK(mcode_android_is_project_dir(d));
        CHECK(mcode_android_detect_app_id(d, app_id, sizeof app_id));
        CHECK_STR(app_id, "com.example.classic.debug");
        CHECK(mcode_android_build_run_cmd(d, MCODE_ANDROID_PROJ_GRADLE, "emulator-5554",
                                          "/opt/my sdk/platform-tools/adb", "/opt/my sdk",
                                          MCODE_ANDROID_SHELL_POSIX, cmd, sizeof cmd));
        CHECK(strstr(cmd, "ANDROID_HOME='/opt/my sdk'") != NULL);
        CHECK(strstr(cmd, "ANDROID_SERIAL=emulator-5554 ./gradlew installDebug && '/opt/my sdk/platform-tools/adb' -s emulator-5554 shell monkey -p com.example.classic.debug -c android.intent.category.LAUNCHER 1") != NULL);
        CHECK(mcode_android_build_run_cmd(d, MCODE_ANDROID_PROJ_GRADLE, "emulator-5554",
                                          "C:\\Android Sdk\\adb.exe", "C:\\Android Sdk",
                                          MCODE_ANDROID_SHELL_POWERSHELL, cmd, sizeof cmd));
        CHECK(strstr(cmd, "$env:ANDROID_SERIAL='emulator-5554'; .\\gradlew.bat installDebug; if ($LASTEXITCODE -eq 0) { & 'C:\\Android Sdk\\adb.exe' -s emulator-5554 shell monkey -p com.example.classic.debug") != NULL);
        CHECK(mcode_android_build_run_cmd(d, MCODE_ANDROID_PROJ_GRADLE, "emulator-5554",
                                          "C:\\Android Sdk\\adb.exe", "C:\\Android Sdk",
                                          MCODE_ANDROID_SHELL_CMD, cmd, sizeof cmd));
        CHECK(strstr(cmd, "set \"ANDROID_SERIAL=emulator-5554\" && gradlew.bat installDebug && \"C:\\Android Sdk\\adb.exe\" -s emulator-5554 shell monkey -p com.example.classic.debug") != NULL);

        /* output-metadata.json takes precedence over build.gradle.kts */
        snprintf(d, sizeof d, "%s/classic/app/build/outputs/apk/debug", root);
        android_test_write_file(d, "output-metadata.json",
                                "{\"version\":3,\"applicationId\":\"com.example.classic.flavorDebug\"}");
        snprintf(d, sizeof d, "%s/classic/", root);
        CHECK(mcode_android_is_project_dir(d));
        CHECK(mcode_android_detect_app_id(d, app_id, sizeof app_id));
        CHECK_STR(app_id, "com.example.classic.flavorDebug");

        /* Single-module root manifest package fallback + Groovy DSL namespace / unsafe id rejection */
        snprintf(d, sizeof d, "%s/single/src/main", root);
        android_test_write_file(d, "AndroidManifest.xml",
                                "<manifest xmlns:android=\"http://schemas.android.com/apk/res/android\" package=\"com.example.legacy\"/>");
        snprintf(d, sizeof d, "%s/single", root);
        android_test_write_file(d, "build.gradle", "applicationId \"${dynamicId}\"\n");
        CHECK(mcode_android_detect_project(d) == MCODE_ANDROID_PROJ_GRADLE);
        CHECK(mcode_android_detect_app_id(d, app_id, sizeof app_id));
        CHECK_STR(app_id, "com.example.legacy");
        /* No wrapper -> falls back to plain gradle */
        CHECK(mcode_android_build_run_cmd(d, MCODE_ANDROID_PROJ_GRADLE, "emulator-5554",
                                          NULL, NULL, MCODE_ANDROID_SHELL_POSIX, cmd, sizeof cmd));
        CHECK(strstr(cmd, "gradle installDebug && adb -s emulator-5554 shell monkey -p com.example.legacy") != NULL);

        /* Root AndroidManifest.xml with unsafe package rejected */
        snprintf(d, sizeof d, "%s/rootman", root);
        android_test_write_file(d, "AndroidManifest.xml", "<manifest package=\"com.bad;rm -rf /\"/>");
        CHECK(mcode_android_detect_project(d) == MCODE_ANDROID_PROJ_GRADLE);
        CHECK(!mcode_android_detect_app_id(d, app_id, sizeof app_id));

        /* Manifest-less AGP 8+ library via build.gradle.kts namespace */
        snprintf(d, sizeof d, "%s/agp_lib", root);
        android_test_write_file(d, "build.gradle.kts",
                                "plugins { id(\"com.android.library\") version \"8.5.0\" }\n"
                                "android {\n"
                                "  namespace = \"com.example.lib\"\n"
                                "  buildTypes { getByName(\"debug\") { applicationIdSuffix = \".dev\" } }\n"
                                "}\n");
        CHECK(mcode_android_detect_project(d) == MCODE_ANDROID_PROJ_GRADLE);
        CHECK(mcode_android_detect_app_id(d, app_id, sizeof app_id));
        CHECK_STR(app_id, "com.example.lib.dev");

        /* Version catalog gradle/libs.versions.toml with com.android.application */
        snprintf(d, sizeof d, "%s/catalog/gradle", root);
        android_test_write_file(d, "libs.versions.toml",
                                "[plugins]\nandroid-app = { id = \"com.android.application\", version = \"8.6.0\" }\n");
        snprintf(d, sizeof d, "%s/catalog", root);
        CHECK(mcode_android_detect_project(d) == MCODE_ANDROID_PROJ_GRADLE);

        /* Multi-module Gradle with custom module name (mobile/src/main/AndroidManifest.xml) */
        snprintf(d, sizeof d, "%s/multi", root);
        android_test_write_file(d, "settings.gradle.kts", "include(\":mobile\")\n");
        snprintf(d, sizeof d, "%s/multi/mobile/src/main", root);
        android_test_write_file(d, "AndroidManifest.xml", "<manifest/>");
        snprintf(d, sizeof d, "%s/multi", root);
        CHECK(mcode_android_detect_project(d) == MCODE_ANDROID_PROJ_GRADLE);

        /* Compose Multiplatform / KMP composeApp/src/androidMain/AndroidManifest.xml */
        snprintf(d, sizeof d, "%s/kmp/composeApp/src/androidMain", root);
        android_test_write_file(d, "AndroidManifest.xml", "<manifest/>");
        snprintf(d, sizeof d, "%s/kmp", root);
        CHECK(mcode_android_detect_project(d) == MCODE_ANDROID_PROJ_GRADLE);

        /* Gradle inside android/ subdir without Flutter/RN */
        snprintf(d, sizeof d, "%s/subgradle/android", root);
        android_test_write_file(d, "build.gradle.kts", "allprojects {}\n");
        android_test_write_file(d, "gradlew", "#!/bin/sh\n");
        snprintf(d, sizeof d, "%s/subgradle", root);
        CHECK(mcode_android_detect_project(d) == MCODE_ANDROID_PROJ_GRADLE);
        CHECK(mcode_android_build_run_cmd(d, MCODE_ANDROID_PROJ_GRADLE, "emulator-5554",
                                          NULL, NULL, MCODE_ANDROID_SHELL_POSIX, cmd, sizeof cmd));
        CHECK(strstr(cmd, "./android/gradlew -p android installDebug") != NULL);

        /* Flutter project (pubspec.yaml + android/) */
        snprintf(d, sizeof d, "%s/flutter", root);
        android_test_write_file(d, "pubspec.yaml", "name: demo\n");
        snprintf(d, sizeof d, "%s/flutter/android", root);
        android_test_write_file(d, "build.gradle.kts", "allprojects {}\n");
        snprintf(d, sizeof d, "%s/flutter", root);
        CHECK(mcode_android_detect_project(d) == MCODE_ANDROID_PROJ_FLUTTER);
        CHECK(mcode_android_build_run_cmd(d, MCODE_ANDROID_PROJ_FLUTTER, "emulator-5554",
                                          NULL, NULL, MCODE_ANDROID_SHELL_POSIX, cmd, sizeof cmd));
        CHECK(strstr(cmd, "flutter run -d emulator-5554") != NULL);

        /* Managed Expo project (no android/ dir) -> expo start --android */
        snprintf(d, sizeof d, "%s/expo", root);
        android_test_write_file(d, "package.json",
                                "{\"name\":\"demo\",\"dependencies\":{\"expo\":\"^52.0.0\",\"react-native\":\"0.76.0\"}}");
        CHECK(mcode_android_detect_project(d) == MCODE_ANDROID_PROJ_EXPO);
        CHECK(mcode_android_build_run_cmd(d, MCODE_ANDROID_PROJ_EXPO, "emulator-5554",
                                          NULL, NULL, MCODE_ANDROID_SHELL_POSIX, cmd, sizeof cmd));
        CHECK(strstr(cmd, "npx expo start --android") != NULL);

        /* Prebuilt Expo project (has android/ dir) -> expo run:android */
        snprintf(d, sizeof d, "%s/expo/android", root);
        CHECK(mcode_mkdir_p(d));
        snprintf(d, sizeof d, "%s/expo", root);
        CHECK(mcode_android_build_run_cmd(d, MCODE_ANDROID_PROJ_EXPO, "emulator-5554",
                                          NULL, NULL, MCODE_ANDROID_SHELL_POSIX, cmd, sizeof cmd));
        CHECK(strstr(cmd, "npx expo run:android") != NULL);

        /* React Native CLI via package.json */
        snprintf(d, sizeof d, "%s/rn", root);
        android_test_write_file(d, "package.json",
                                "{\"name\":\"demo\",\"dependencies\":{\"react-native\":\"0.76.0\"}}");
        CHECK(mcode_android_detect_project(d) == MCODE_ANDROID_PROJ_REACT_NATIVE);
        CHECK(mcode_android_build_run_cmd(d, MCODE_ANDROID_PROJ_REACT_NATIVE, "emulator-5554",
                                          NULL, NULL, MCODE_ANDROID_SHELL_POSIX, cmd, sizeof cmd));
        CHECK(strstr(cmd, "npx react-native run-android") != NULL);

        /* Capacitor Android via package.json */
        snprintf(d, sizeof d, "%s/cap", root);
        android_test_write_file(d, "package.json",
                                "{\"name\":\"demo\",\"devDependencies\":{\"@capacitor/android\":\"^6.0.0\"}}");
        CHECK(mcode_android_detect_project(d) == MCODE_ANDROID_PROJ_CAPACITOR);
        CHECK(mcode_android_build_run_cmd(d, MCODE_ANDROID_PROJ_CAPACITOR, "emulator-5554",
                                          NULL, NULL, MCODE_ANDROID_SHELL_POSIX, cmd, sizeof cmd));
        CHECK(strstr(cmd, "npx cap run android") != NULL);

        /* Negative: plain Spring Boot / Java Gradle project */
        snprintf(d, sizeof d, "%s/spring", root);
        android_test_write_file(d, "settings.gradle.kts", "rootProject.name = \"api\"\n");
        android_test_write_file(d, "build.gradle.kts",
                                "plugins { id(\"org.springframework.boot\") version \"3.3.0\" }\n");
        snprintf(d, sizeof d, "%s/spring/src/main/java", root);
        android_test_write_file(d, "App.java", "class App {}\n");
        snprintf(d, sizeof d, "%s/spring", root);
        CHECK(mcode_android_detect_project(d) == MCODE_ANDROID_PROJ_NONE);

        /* Negative: plain Node/web project with deceptive package names */
        snprintf(d, sizeof d, "%s/web", root);
        android_test_write_file(d, "package.json",
                                "{\"name\":\"web\",\"dependencies\":{\"react\":\"^18.0.0\",\"exponential-backoff\":\"^3.0.0\"}}");
        CHECK(mcode_android_detect_project(d) == MCODE_ANDROID_PROJ_NONE);

        /* 0d. local.properties sdk.dir unescaping, APK metadata/ABI selection, and adb parsers */
        {
            char lp_sdk[512] = "";
            snprintf(d, sizeof d, "%s/localprops", root);
            android_test_write_file(d, "local.properties",
                                    "# Android Studio generated\n"
                                    "sdk.dir=C\\:\\\\Users\\\\Dev\\u0020One\\\\Android\\\\Sdk\n");
            CHECK(mcode_android_read_local_sdk_dir(d, lp_sdk, sizeof lp_sdk));
            CHECK_STR(lp_sdk, "C:\\Users\\Dev One\\Android\\Sdk");

            /* APK discovery: exact debug variant + preferred ABI beats mismatched ABI & release */
            char apk_found[2048] = "";
            char aid_found[256] = "";
            snprintf(d, sizeof d, "%s/apkproj/app/build/outputs/apk/release", root);
            android_test_write_file(d, "app-release.apk", "rel");
            android_test_write_file(d, "output-metadata.json",
                                    "{\"variantName\":\"release\",\"applicationId\":\"com.example.rel\","
                                    "\"elements\":[{\"outputFile\":\"app-release.apk\"}]}");
            snprintf(d, sizeof d, "%s/apkproj/app/build/outputs/apk/demo/debug", root);
            android_test_write_file(d, "app-demo-debug.apk", "demo");
            android_test_write_file(d, "output-metadata.json",
                                    "{\"variantName\":\"demoDebug\",\"applicationId\":\"com.example.demo\","
                                    "\"elements\":[{\"outputFile\":\"app-demo-debug.apk\"}]}");
            snprintf(d, sizeof d, "%s/apkproj/app/build/outputs/apk/debug", root);
            android_test_write_file(d, "app-x86_64-debug.apk", "x86");
            android_test_write_file(d, "app-arm64-v8a-debug.apk", "arm");
            android_test_write_file(d, "output-metadata.json",
                                    "{\"variantName\":\"debug\",\"applicationId\":\"com.example.app.debug\","
                                    "\"elements\":["
                                    "{\"outputFile\":\"app-x86_64-debug.apk\",\"filters\":[{\"filterType\":\"ABI\",\"value\":\"x86_64\"}]},"
                                    "{\"outputFile\":\"app-arm64-v8a-debug.apk\",\"filters\":[{\"filterType\":\"ABI\",\"value\":\"arm64-v8a\"}]}"
                                    "]}");
            snprintf(d, sizeof d, "%s/apkproj", root);
            CHECK(mcode_android_find_debug_apk(d, "app", "arm64-v8a",
                                               apk_found, sizeof apk_found,
                                               aid_found, sizeof aid_found));
            CHECK(strstr(apk_found, "app-arm64-v8a-debug.apk") != NULL);
            CHECK_STR(aid_found, "com.example.app.debug");
            CHECK(mcode_android_find_debug_apk(d, ":app", "x86_64",
                                               apk_found, sizeof apk_found,
                                               aid_found, sizeof aid_found));
            CHECK(strstr(apk_found, "app-x86_64-debug.apk") != NULL);

            /* resolve-activity parser */
            char comp[256] = "";
            CHECK(mcode_android_parse_resolved_activity(
                "priority=0 preferredOrder=0 match=0x108000\n"
                "com.example.app.debug/com.example.app.MainActivity\n",
                "com.example.app.debug", comp, sizeof comp));
            CHECK_STR(comp, "com.example.app.debug/com.example.app.MainActivity");
            CHECK(!mcode_android_parse_resolved_activity(
                "com.other.app/.MainActivity\n",
                "com.example.app.debug", comp, sizeof comp));
            CHECK(!mcode_android_parse_resolved_activity(
                "No activity found\n",
                "com.example.app.debug", comp, sizeof comp));

            /* install & launch output checks */
            CHECK(mcode_android_install_output_ok("Performing Streamed Install\nSuccess\n"));
            CHECK(!mcode_android_install_output_ok("Failure [INSTALL_FAILED_TEST_ONLY]\n"));
            CHECK(!mcode_android_install_output_ok("Success\nFailure [INSTALL_FAILED_UPDATE_INCOMPATIBLE]\n"));
            CHECK(!mcode_android_install_output_ok("Unsuccessful\n"));
            CHECK(mcode_android_launch_output_ok("Starting: Intent { cmp=com.a/.Main }\nStatus: ok\nLaunchState: COLD\n"));
            CHECK(!mcode_android_launch_output_ok("Error type 3\nError: Activity class does not exist.\n"));
            CHECK(!mcode_android_launch_output_ok("Status: timeout\n"));
            CHECK(!mcode_android_launch_output_ok("java.lang.SecurityException: Permission Denial\n"));
        }

        /* 0e. Release AAB build command generation and .aab output discovery */
        {
            char aab_cmd[2048] = "";
            char aab_found[2048] = "";

            CHECK(!mcode_android_build_aab_cmd(NULL, MCODE_ANDROID_PROJ_GRADLE, NULL, NULL,
                                               MCODE_ANDROID_SHELL_POSIX, aab_cmd, sizeof aab_cmd));
            CHECK(!mcode_android_build_aab_cmd(d, MCODE_ANDROID_PROJ_NONE, NULL, NULL,
                                               MCODE_ANDROID_SHELL_POSIX, aab_cmd, sizeof aab_cmd));
            CHECK(!mcode_android_build_aab_cmd(d, MCODE_ANDROID_PROJ_GRADLE, NULL, NULL,
                                               MCODE_ANDROID_SHELL_POSIX, aab_cmd, 8));

            /* Classic Gradle app module + wrapper across POSIX / PowerShell / CMD */
            snprintf(d, sizeof d, "%s/classic", root);
            CHECK(mcode_android_build_aab_cmd(d, MCODE_ANDROID_PROJ_GRADLE,
                                              "/opt/my sdk", "/opt/Android Studio/jbr",
                                              MCODE_ANDROID_SHELL_POSIX, aab_cmd, sizeof aab_cmd));
            CHECK(strstr(aab_cmd, "ANDROID_HOME='/opt/my sdk'") != NULL);
            CHECK(strstr(aab_cmd, "JAVA_HOME='/opt/Android Studio/jbr'") != NULL);
            CHECK(strstr(aab_cmd, "sh ./gradlew :app:bundleRelease") != NULL);

            CHECK(mcode_android_build_aab_cmd(d, MCODE_ANDROID_PROJ_GRADLE,
                                              "C:\\Android Sdk", "C:\\Program Files\\jbr",
                                              MCODE_ANDROID_SHELL_POWERSHELL, aab_cmd, sizeof aab_cmd));
            CHECK(strstr(aab_cmd, "$env:ANDROID_HOME='C:\\Android Sdk';") != NULL);
            CHECK(strstr(aab_cmd, "$env:JAVA_HOME='C:\\Program Files\\jbr';") != NULL);
            CHECK(strstr(aab_cmd, ".\\gradlew.bat :app:bundleRelease") != NULL);

            CHECK(mcode_android_build_aab_cmd(d, MCODE_ANDROID_PROJ_GRADLE,
                                              "C:\\Android Sdk", NULL,
                                              MCODE_ANDROID_SHELL_CMD, aab_cmd, sizeof aab_cmd));
            CHECK(strstr(aab_cmd, "set \"ANDROID_HOME=C:\\Android Sdk\" && ") != NULL);
            CHECK(strstr(aab_cmd, "gradlew.bat :app:bundleRelease") != NULL);

            /* Single-module root Gradle without wrapper */
            snprintf(d, sizeof d, "%s/single", root);
            CHECK(mcode_android_build_aab_cmd(d, MCODE_ANDROID_PROJ_GRADLE, NULL, NULL,
                                              MCODE_ANDROID_SHELL_POSIX, aab_cmd, sizeof aab_cmd));
            CHECK_STR(aab_cmd, "gradle bundleRelease");

            /* Multi-module custom app module */
            snprintf(d, sizeof d, "%s/multi", root);
            CHECK(mcode_android_build_aab_cmd(d, MCODE_ANDROID_PROJ_GRADLE, NULL, NULL,
                                              MCODE_ANDROID_SHELL_POSIX, aab_cmd, sizeof aab_cmd));
            CHECK_STR(aab_cmd, "gradle :mobile:bundleRelease");

            /* Sub-gradle inside android/ */
            snprintf(d, sizeof d, "%s/subgradle/", root);
            CHECK(mcode_android_build_aab_cmd(d, MCODE_ANDROID_PROJ_GRADLE, "/opt/sdk", NULL,
                                              MCODE_ANDROID_SHELL_POSIX, aab_cmd, sizeof aab_cmd));
            CHECK(strstr(aab_cmd, "(cd android && ANDROID_HOME=/opt/sdk ANDROID_SDK_ROOT=/opt/sdk sh ./gradlew bundleRelease)") != NULL);
            CHECK(mcode_android_build_aab_cmd(d, MCODE_ANDROID_PROJ_GRADLE, NULL, NULL,
                                              MCODE_ANDROID_SHELL_POWERSHELL, aab_cmd, sizeof aab_cmd));
            CHECK(strstr(aab_cmd, "Push-Location android; try { gradle bundleRelease } finally { Pop-Location }") != NULL);
            CHECK(mcode_android_build_aab_cmd(d, MCODE_ANDROID_PROJ_GRADLE, NULL, NULL,
                                              MCODE_ANDROID_SHELL_CMD, aab_cmd, sizeof aab_cmd));
            CHECK(strstr(aab_cmd, "cmd /c \"cd /d android && gradle bundleRelease\"") != NULL);

            /* Flutter */
            snprintf(d, sizeof d, "%s/flutter", root);
            CHECK(mcode_android_build_aab_cmd(d, MCODE_ANDROID_PROJ_FLUTTER, "/opt/sdk", NULL,
                                              MCODE_ANDROID_SHELL_POSIX, aab_cmd, sizeof aab_cmd));
            CHECK(strstr(aab_cmd, "ANDROID_HOME=/opt/sdk ANDROID_SDK_ROOT=/opt/sdk flutter build appbundle --release") != NULL);

            /* React Native: without android/ -> CLI fallback; with android/ -> Gradle bundleRelease */
            snprintf(d, sizeof d, "%s/rn", root);
            CHECK(mcode_android_build_aab_cmd(d, MCODE_ANDROID_PROJ_REACT_NATIVE, NULL, NULL,
                                              MCODE_ANDROID_SHELL_POSIX, aab_cmd, sizeof aab_cmd));
            CHECK_STR(aab_cmd, "npx react-native build-android --mode=release");
            snprintf(d, sizeof d, "%s/rn/android/app", root);
            android_test_write_file(d, "build.gradle", "android {}\n");
            snprintf(d, sizeof d, "%s/rn/android", root);
            android_test_write_file(d, "gradlew", "#!/bin/sh\n");
            snprintf(d, sizeof d, "%s/rn", root);
            CHECK(mcode_android_build_aab_cmd(d, MCODE_ANDROID_PROJ_REACT_NATIVE, "/opt/sdk", NULL,
                                              MCODE_ANDROID_SHELL_POSIX, aab_cmd, sizeof aab_cmd));
            CHECK(strstr(aab_cmd, "(cd android && ANDROID_HOME=/opt/sdk ANDROID_SDK_ROOT=/opt/sdk sh ./gradlew :app:bundleRelease)") != NULL);

            /* Expo: prebuilt (has android/) -> Gradle bundleRelease; managed (no android/) -> EAS */
            snprintf(d, sizeof d, "%s/expo", root);
            CHECK(mcode_android_build_aab_cmd(d, MCODE_ANDROID_PROJ_EXPO, NULL, NULL,
                                              MCODE_ANDROID_SHELL_POSIX, aab_cmd, sizeof aab_cmd));
            CHECK_STR(aab_cmd, "(cd android && gradle bundleRelease)");
            snprintf(d, sizeof d, "%s/expo_managed", root);
            android_test_write_file(d, "package.json", "{\"dependencies\":{\"expo\":\"^52.0.0\"}}");
            CHECK(mcode_android_build_aab_cmd(d, MCODE_ANDROID_PROJ_EXPO, NULL, NULL,
                                              MCODE_ANDROID_SHELL_POSIX, aab_cmd, sizeof aab_cmd));
            CHECK_STR(aab_cmd, "npx eas build --platform android");

            /* Capacitor: cap sync android + Gradle bundleRelease */
            snprintf(d, sizeof d, "%s/cap/android", root);
            android_test_write_file(d, "gradlew", "#!/bin/sh\n");
            android_test_write_file(d, "gradlew.bat", "@echo off\r\n");
            snprintf(d, sizeof d, "%s/cap/android/app", root);
            android_test_write_file(d, "build.gradle", "android {}\n");
            snprintf(d, sizeof d, "%s/cap", root);
            CHECK(mcode_android_build_aab_cmd(d, MCODE_ANDROID_PROJ_CAPACITOR, "/opt/sdk", NULL,
                                              MCODE_ANDROID_SHELL_POSIX, aab_cmd, sizeof aab_cmd));
            CHECK(strstr(aab_cmd, "npx cap sync android && (cd android && ANDROID_HOME=/opt/sdk ANDROID_SDK_ROOT=/opt/sdk sh ./gradlew :app:bundleRelease)") != NULL);
            CHECK(mcode_android_build_aab_cmd(d, MCODE_ANDROID_PROJ_CAPACITOR, NULL, NULL,
                                              MCODE_ANDROID_SHELL_POWERSHELL, aab_cmd, sizeof aab_cmd));
            CHECK(strstr(aab_cmd, "npx cap sync android; if ($LASTEXITCODE -eq 0) { Push-Location android; try { .\\gradlew.bat :app:bundleRelease } finally { Pop-Location } }") != NULL);

            /* Release .aab discovery: ignores debug, prefers release, finds Flutter & RN paths */
            snprintf(d, sizeof d, "%s/classic", root);
            CHECK(!mcode_android_find_release_aab(d, aab_found, sizeof aab_found));
            snprintf(d, sizeof d, "%s/classic/app/build/outputs/bundle/debug", root);
            android_test_write_file(d, "app-debug.aab", "dbg");
            snprintf(d, sizeof d, "%s/classic", root);
            CHECK(!mcode_android_find_release_aab(d, aab_found, sizeof aab_found));
            snprintf(d, sizeof d, "%s/classic/app/build/outputs/bundle/staging", root);
            android_test_write_file(d, "app-staging.aab", "stg");
            snprintf(d, sizeof d, "%s/classic/app/build/outputs/bundle/release", root);
            android_test_write_file(d, "app-release.aab", "rel");
            snprintf(d, sizeof d, "%s/classic", root);
            CHECK(mcode_android_find_release_aab(d, aab_found, sizeof aab_found));
            CHECK(strstr(aab_found, "app-release.aab") != NULL);

            snprintf(d, sizeof d, "%s/flutter/build/app/outputs/bundle/release", root);
            android_test_write_file(d, "app-release.aab", "flrel");
            snprintf(d, sizeof d, "%s/flutter", root);
            CHECK(mcode_android_find_release_aab(d, aab_found, sizeof aab_found));
            CHECK(strstr(aab_found, "build/app/outputs/bundle/release/app-release.aab") != NULL);

            snprintf(d, sizeof d, "%s/rn/android/app/build/outputs/bundle/prodRelease", root);
            android_test_write_file(d, "app-prod-release.aab", "rnrel");
            snprintf(d, sizeof d, "%s/rn", root);
            CHECK(mcode_android_find_release_aab(d, aab_found, sizeof aab_found));
            CHECK(strstr(aab_found, "app-prod-release.aab") != NULL);

            /* Night mode parser & ADB tool validation */
            CHECK(mcode_android_parse_night_mode("Night mode: yes\n") == 1);
            CHECK(mcode_android_parse_night_mode("Night mode: no\r\n") == 0);
            CHECK(mcode_android_parse_night_mode("Night mode: auto\n") == -1);
            CHECK(mcode_android_parse_night_mode(NULL) == -1);
            CHECK(!mcode_android_run_adb_tool(NULL, MCODE_ANDROID_TOOL_CLEAR_DATA, "com.example.demo"));
            mcode_android_mgr *vmgr = mcode_android_create();
            CHECK(vmgr != NULL);
            if (vmgr) {
                CHECK(!mcode_android_run_adb_tool(vmgr, MCODE_ANDROID_TOOL_UNINSTALL, NULL));
                CHECK(!mcode_android_run_adb_tool(vmgr, MCODE_ANDROID_TOOL_UNINSTALL, "com.bad;rm -rf /"));
                CHECK(!mcode_android_run_adb_tool(vmgr, MCODE_ANDROID_TOOL_CLEAR_DATA, "nodot"));
                CHECK(!mcode_android_run_adb_tool(vmgr, MCODE_ANDROID_TOOL_FORCE_STOP, ""));
                mcode_android_destroy(vmgr);
            }

            /* Keystore creation validation + mock keytool invocation */
            {
                char old_kt[512] = "";
                const char *ekt = getenv("MCODE_ANDROID_KEYTOOL");
                if (ekt) snprintf(old_kt, sizeof old_kt, "%s", ekt);

                char ks_err[256] = "";
                CHECK(!mcode_android_create_keystore("", "secret123", "upload", "secret123",
                                                     "Demo", "", 25, ks_err, sizeof ks_err));
                CHECK(!mcode_android_create_keystore("out.jks", "12345", "upload", "12345",
                                                     "Demo", "", 25, ks_err, sizeof ks_err));
                CHECK(!mcode_android_create_keystore("out.jks", "secret123", "", "secret123",
                                                     "Demo", "", 25, ks_err, sizeof ks_err));
                CHECK(!mcode_android_create_keystore("out.jks", "secret123", "upload", "secret123",
                                                     "", "", 25, ks_err, sizeof ks_err));

                char mock_kt[MCODE_PATH_MAX], kt_log[MCODE_PATH_MAX], ks_out[MCODE_PATH_MAX];
                snprintf(kt_log, sizeof kt_log, "%s/kt.log", root);
                snprintf(ks_out, sizeof ks_out, "%s/keys/upload.jks", root);
#ifdef _WIN32
                snprintf(mock_kt, sizeof mock_kt, "%s\\keytool.cmd", root);
                for (char *p = mock_kt; *p; ++p) if (*p == '/') *p = '\\';
                char kt_log_win[MCODE_PATH_MAX];
                snprintf(kt_log_win, sizeof kt_log_win, "%s", kt_log);
                for (char *p = kt_log_win; *p; ++p) if (*p == '/') *p = '\\';
                FILE *kf = fopen(mock_kt, "wb");
                CHECK(kf != NULL);
                if (kf) {
                    fprintf(kf,
                            "@echo off\r\n"
                            "setlocal enabledelayedexpansion\r\n"
                            "set \"ARGS=\"\r\n"
                            "set \"KS=\"\r\n"
                            ":loop\r\n"
                            "if \"%%~1\"==\"\" goto done\r\n"
                            "set \"ARGS=!ARGS! %%~1\"\r\n"
                            "if \"%%~1\"==\"-keystore\" set \"KS=%%~2\"\r\n"
                            "shift\r\n"
                            "goto loop\r\n"
                            ":done\r\n"
                            ">> \"%s\" echo ARGS=!ARGS!\r\n"
                            ">> \"%s\" echo SP=!MCODE_KS_STOREPASS!\r\n"
                            ">> \"%s\" echo KP=!MCODE_KS_KEYPASS!\r\n"
                            "if not \"!KS!\"==\"\" > \"!KS!\" echo MOCK_KEYSTORE\r\n"
                            "exit /b 0\r\n",
                            kt_log_win, kt_log_win, kt_log_win);
                    fclose(kf);
                }
                _putenv_s("MCODE_ANDROID_KEYTOOL", mock_kt);
#else
                snprintf(mock_kt, sizeof mock_kt, "%s/keytool", root);
                FILE *kf = fopen(mock_kt, "wb");
                CHECK(kf != NULL);
                if (kf) {
                    fprintf(kf,
                            "#!/bin/sh\n"
                            "printf 'ARGS=%%s\\n' \"$*\" >> '%s'\n"
                            "printf 'SP=%%s\\nKP=%%s\\n' \"$MCODE_KS_STOREPASS\" \"$MCODE_KS_KEYPASS\" >> '%s'\n"
                            "ks=''\n"
                            "while [ $# -gt 0 ]; do\n"
                            "  if [ \"$1\" = \"-keystore\" ]; then ks=\"$2\"; shift; fi\n"
                            "  shift\n"
                            "done\n"
                            "if [ -n \"$ks\" ]; then printf 'MOCK_KEYSTORE' > \"$ks\"; fi\n"
                            "exit 0\n",
                            kt_log, kt_log);
                    fclose(kf);
                    chmod(mock_kt, 0755);
                }
                setenv("MCODE_ANDROID_KEYTOOL", mock_kt, 1);
#endif
                char resolved_kt[1024] = "";
                CHECK(mcode_android_resolve_keytool(resolved_kt, sizeof resolved_kt));
                CHECK_STR(resolved_kt, mock_kt);

                CHECK(mcode_android_create_keystore(ks_out, "secret123", "upload", "secret123",
                                                    "Acme, Inc.", "Dev+Ops", 25,
                                                    ks_err, sizeof ks_err));
                FILE *lf = fopen(kt_log, "rb");
                CHECK(lf != NULL);
                if (lf) {
                    char lbuf[2048] = "";
                    size_t ln = fread(lbuf, 1, sizeof lbuf - 1, lf);
                    lbuf[ln] = '\0';
                    fclose(lf);
                    CHECK(strstr(lbuf, "-genkeypair") != NULL);
                    CHECK(strstr(lbuf, "-storetype PKCS12") != NULL);
                    CHECK(strstr(lbuf, "-keyalg RSA") != NULL);
                    CHECK(strstr(lbuf, "-keysize 2048") != NULL);
                    CHECK(strstr(lbuf, "-validity 9125") != NULL);
                    CHECK(strstr(lbuf, "-alias upload") != NULL);
                    CHECK(strstr(lbuf, "-storepass:env MCODE_KS_STOREPASS") != NULL);
                    CHECK(strstr(lbuf, "SP=secret123") != NULL);
                    CHECK(strstr(lbuf, "KP=secret123") != NULL);
                    CHECK(strstr(lbuf, "CN=Acme\\, Inc., O=Dev\\+Ops") != NULL);
                }
                /* Must refuse overwriting an existing keystore */
                CHECK(!mcode_android_create_keystore(ks_out, "secret123", "upload", "secret123",
                                                     "Acme", "", 25, ks_err, sizeof ks_err));
                CHECK(strstr(ks_err, "already exists") != NULL);

                /* keytool -list -v alias parser: keeps PrivateKeyEntry & keyEntry, skips trustedCertEntry, dedups */
                {
                    const char *kt_out =
                        "Keystore type: PKCS12\r\n"
                        "Your keystore contains 4 entries\r\n\r\n"
                        "Alias name: my key, 2\r\n"
                        "Creation date: Dec 25, 2026\r\n"
                        "Entry type: PrivateKeyEntry\r\n"
                        "Alias name: ca-root\r\n"
                        "Entry type: trustedCertEntry\r\n"
                        "Alias name: upload\r\n"
                        "Entry type: keyEntry\r\n"
                        "Alias name: upload\r\n"
                        "Entry type: PrivateKeyEntry\r\n";
                    char aliases[8][128];
                    int n = mcode_android_parse_keytool_aliases(kt_out, aliases, 8);
                    CHECK(n == 2);
                    if (n == 2) {
                        CHECK_STR(aliases[0], "my key, 2");
                        CHECK_STR(aliases[1], "upload");
                    }
                    int n2 = mcode_android_parse_keytool_aliases("Alias name: single-key\n", aliases, 8);
                    CHECK(n2 == 1 && strcmp(aliases[0], "single-key") == 0);
                }

                /* Verify signing checks storepass, alias, keypass, and PKCS12 mismatch */
                {
                    char vkt[MCODE_PATH_MAX], vks[MCODE_PATH_MAX];
                    snprintf(vks, sizeof vks, "%s/keys/upload.jks", root);
#ifdef _WIN32
                    snprintf(vkt, sizeof vkt, "%s/verify_kt.cmd", root);
                    FILE *vf = fopen(vkt, "wb");
                    CHECK(vf != NULL);
                    if (vf) {
                        fprintf(vf,
                                "@echo off\r\n"
                                "set \"AL=\"\r\n"
                                ":loop\r\n"
                                "if \"%%~1\"==\"\" goto chk\r\n"
                                "if \"%%~1\"==\"-alias\" ( set \"AL=%%~2\" & shift & shift & goto loop )\r\n"
                                "shift\r\n"
                                "goto loop\r\n"
                                ":chk\r\n"
                                "if not \"%%MCODE_KS_STOREPASS%%\"==\"storepw1\" (\r\n"
                                "  echo keytool error: java.io.IOException: Keystore password was incorrect\r\n"
                                "  exit /b 1\r\n"
                                ")\r\n"
                                "if not \"%%AL%%\"==\"upload\" (\r\n"
                                "  echo keytool error: java.lang.Exception: Alias ^<%%AL%%^> does not exist\r\n"
                                "  exit /b 1\r\n"
                                ")\r\n"
                                "if \"%%MCODE_KS_KEYPASS%%\"==\"p12mismatch\" (\r\n"
                                "  echo Warning: Different store and key passwords not supported for PKCS12 KeyStores.\r\n"
                                "  exit /b 0\r\n"
                                ")\r\n"
                                "if not \"%%MCODE_KS_KEYPASS%%\"==\"keypw2\" (\r\n"
                                "  echo keytool error: java.security.UnrecoverableKeyException: Cannot recover key\r\n"
                                "  exit /b 1\r\n"
                                ")\r\n"
                                "echo -----BEGIN NEW CERTIFICATE REQUEST-----\r\n"
                                "exit /b 0\r\n");
                        fclose(vf);
                    }
                    _putenv_s("MCODE_ANDROID_KEYTOOL", vkt);
#else
                    snprintf(vkt, sizeof vkt, "%s/verify_kt", root);
                    FILE *vf = fopen(vkt, "wb");
                    CHECK(vf != NULL);
                    if (vf) {
                        fprintf(vf,
                                "#!/bin/sh\n"
                                "al=\"\"\n"
                                "while [ $# -gt 0 ]; do\n"
                                "  if [ \"$1\" = \"-alias\" ]; then al=\"$2\"; shift; fi\n"
                                "  shift\n"
                                "done\n"
                                "if [ \"$MCODE_KS_STOREPASS\" != \"storepw1\" ]; then\n"
                                "  echo 'keytool error: java.io.IOException: Keystore password was incorrect'\n"
                                "  exit 1\n"
                                "fi\n"
                                "if [ \"$al\" != \"upload\" ]; then\n"
                                "  echo \"keytool error: java.lang.Exception: Alias <$al> does not exist\"\n"
                                "  exit 1\n"
                                "fi\n"
                                "if [ \"$MCODE_KS_KEYPASS\" = \"p12mismatch\" ]; then\n"
                                "  echo 'Warning: Different store and key passwords not supported for PKCS12 KeyStores.'\n"
                                "  exit 0\n"
                                "fi\n"
                                "if [ \"$MCODE_KS_KEYPASS\" != \"keypw2\" ]; then\n"
                                "  echo 'keytool error: java.security.UnrecoverableKeyException: Cannot recover key'\n"
                                "  exit 1\n"
                                "fi\n"
                                "echo '-----BEGIN NEW CERTIFICATE REQUEST-----'\n"
                                "exit 0\n");
                        fclose(vf);
                        chmod(vkt, 0755);
                    }
                    setenv("MCODE_ANDROID_KEYTOOL", vkt, 1);
#endif
                    mcode_android_signing sg;
                    memset(&sg, 0, sizeof sg);
                    snprintf(sg.store_path, sizeof sg.store_path, "%s", vks);
                    snprintf(sg.store_pass, sizeof sg.store_pass, "wrongstore");
                    snprintf(sg.key_alias, sizeof sg.key_alias, "upload");
                    snprintf(sg.key_pass, sizeof sg.key_pass, "keypw2");
                    char resolved[1024] = "";
                    CHECK(!mcode_android_verify_signing(&sg, root, resolved, sizeof resolved,
                                                        NULL, ks_err, sizeof ks_err));
                    CHECK(strstr(ks_err, "Incorrect keystore password") != NULL);

                    snprintf(sg.store_pass, sizeof sg.store_pass, "storepw1");
                    snprintf(sg.key_alias, sizeof sg.key_alias, "missing");
                    CHECK(!mcode_android_verify_signing(&sg, root, resolved, sizeof resolved,
                                                        NULL, ks_err, sizeof ks_err));
                    CHECK(strstr(ks_err, "was not found") != NULL);

                    snprintf(sg.key_alias, sizeof sg.key_alias, "upload");
                    snprintf(sg.key_pass, sizeof sg.key_pass, "wrongkey");
                    CHECK(!mcode_android_verify_signing(&sg, root, resolved, sizeof resolved,
                                                        NULL, ks_err, sizeof ks_err));
                    CHECK(strstr(ks_err, "Incorrect key password") != NULL);

                    snprintf(sg.key_pass, sizeof sg.key_pass, "p12mismatch");
                    CHECK(!mcode_android_verify_signing(&sg, root, resolved, sizeof resolved,
                                                        NULL, ks_err, sizeof ks_err));
                    CHECK(strstr(ks_err, "PKCS12") != NULL);

                    snprintf(sg.key_pass, sizeof sg.key_pass, "keypw2");
                    CHECK(mcode_android_verify_signing(&sg, root, resolved, sizeof resolved,
                                                       NULL, ks_err, sizeof ks_err));
                    CHECK_STR(resolved, vks);
                }

#ifdef _WIN32
                _putenv_s("MCODE_ANDROID_KEYTOOL", old_kt);
#else
                if (old_kt[0]) setenv("MCODE_ANDROID_KEYTOOL", old_kt, 1);
                else unsetenv("MCODE_ANDROID_KEYTOOL");
#endif
            }
        }
    }
    /* 1. Device list parser (CRLF + daemon banner + states + models) */
    const char *dev_txt =
        "* daemon not running; starting now at tcp:5037\r\n"
        "* daemon started successfully\r\n"
        "List of devices attached\r\n"
        "emulator-5554          device product:sdk_gphone64_arm64 model:sdk_gphone64_arm64 device:emu64a transport_id:1\r\n"
        "R58M123456A            device usb:1-1 product:dm1q model:Pixel_9_Pro device:dm1q transport_id:2\r\n"
        "emulator-5556          offline transport_id:3\r\n"
        "ABC999                 unauthorized transport_id:4\r\n";
    mcode_android_device devs[8];
    int dn = mcode_android_parse_devices(dev_txt, devs, 8);
    CHECK(dn == 4);
    if (dn == 4) {
        CHECK_STR(devs[0].serial, "emulator-5554");
        CHECK(devs[0].is_emulator && devs[0].state == MCODE_ANDROID_DEV_ONLINE);
        CHECK_STR(devs[1].serial, "R58M123456A");
        CHECK(!devs[1].is_emulator && devs[1].state == MCODE_ANDROID_DEV_ONLINE);
        CHECK_STR(devs[1].model, "Pixel 9 Pro");
        CHECK(devs[2].is_emulator && devs[2].state == MCODE_ANDROID_DEV_OFFLINE);
        CHECK(!devs[3].is_emulator && devs[3].state == MCODE_ANDROID_DEV_UNAUTHORIZED);
    }

    /* 2. AVD list parser (skips INFO/WARNING log lines) */
    const char *avd_txt =
        "INFO    | Storing crashdata in: /tmp/emu\r\n"
        "Pixel_10a\r\n"
        "Medium_Phone_API_35\n"
        "WARNING | ignoring extra line\n";
    mcode_android_avd avds[8];
    int an = mcode_android_parse_avds(avd_txt, avds, 8);
    CHECK(an == 2);
    if (an == 2) {
        CHECK_STR(avds[0].name, "Pixel_10a");
        CHECK_STR(avds[0].display_name, "Pixel 10a");
        CHECK_STR(avds[1].name, "Medium_Phone_API_35");
        CHECK_STR(avds[1].display_name, "Medium Phone API 35");
    }

    /* 3. Raw screencap decoder: 16-byte RGBA8888, 12-byte BGRA8888, RGB565, 2x downscale, bad inputs */
    {
        unsigned char raw[16 + 4 * 2 * 4];
        write_le32_bytes(raw + 0, 4);
        write_le32_bytes(raw + 4, 2);
        write_le32_bytes(raw + 8, 1); /* RGBA_8888 */
        write_le32_bytes(raw + 12, 0);
        for (int i = 0; i < 8; ++i) {
            raw[16 + i * 4 + 0] = (unsigned char)(10 + i);
            raw[16 + i * 4 + 1] = 120;
            raw[16 + i * 4 + 2] = 200;
            raw[16 + i * 4 + 3] = 255;
        }
        unsigned char *rgba = NULL;
        int fw = 0, fh = 0, dw = 0, dh = 0;
        CHECK(mcode_android_decode_screencap(raw, sizeof raw, &rgba, &fw, &fh, &dw, &dh));
        CHECK(rgba != NULL && fw == 4 && fh == 2 && dw == 4 && dh == 2);
        if (rgba) {
            CHECK(rgba[0] == 10 && rgba[1] == 120 && rgba[2] == 200 && rgba[3] == 255);
            free(rgba);
        }

        /* 12-byte header BGRA_8888 */
        unsigned char bgra[12 + 2 * 2 * 4];
        write_le32_bytes(bgra + 0, 2);
        write_le32_bytes(bgra + 4, 2);
        write_le32_bytes(bgra + 8, 5); /* BGRA_8888 */
        for (int i = 0; i < 4; ++i) {
            bgra[12 + i * 4 + 0] = 30;  /* B */
            bgra[12 + i * 4 + 1] = 140; /* G */
            bgra[12 + i * 4 + 2] = 250; /* R */
            bgra[12 + i * 4 + 3] = 255;
        }
        CHECK(mcode_android_decode_screencap(bgra, sizeof bgra, &rgba, &fw, &fh, &dw, &dh));
        CHECK(rgba != NULL && fw == 2 && fh == 2 && rgba[0] == 250 && rgba[1] == 140 && rgba[2] == 30);
        free(rgba);

        /* 16-byte header RGB_565 (pure red 0xF800 -> R=255, G=0, B=0) */
        unsigned char rgb565[16 + 2 * 1 * 2];
        write_le32_bytes(rgb565 + 0, 2);
        write_le32_bytes(rgb565 + 4, 1);
        write_le32_bytes(rgb565 + 8, 4); /* RGB_565 */
        write_le32_bytes(rgb565 + 12, 0);
        rgb565[16] = 0x00; rgb565[17] = 0xF8;
        rgb565[18] = 0x1F; rgb565[19] = 0x00; /* pure blue */
        CHECK(mcode_android_decode_screencap(rgb565, sizeof rgb565, &rgba, &fw, &fh, &dw, &dh));
        CHECK(rgba != NULL && fw == 2 && fh == 1 && rgba[0] == 255 && rgba[1] == 0 && rgba[2] == 0 &&
              rgba[4] == 0 && rgba[5] == 0 && rgba[6] == 255);
        free(rgba);

        /* Oversized 1080 x 1920 -> 2x downscale to 540 x 960 while preserving device_w/h */
        size_t big_sz = 16 + (size_t)1080 * 1920 * 4;
        unsigned char *big = (unsigned char *)calloc(1, big_sz);
        CHECK(big != NULL);
        if (big) {
            write_le32_bytes(big + 0, 1080);
            write_le32_bytes(big + 4, 1920);
            write_le32_bytes(big + 8, 1);
            big[16] = 200; big[17] = 100; big[18] = 50; big[19] = 255;
            CHECK(mcode_android_decode_screencap(big, big_sz, &rgba, &fw, &fh, &dw, &dh));
            CHECK(rgba != NULL && fw == 540 && fh == 960 && dw == 1080 && dh == 1920);
            free(rgba);
            free(big);
        }

        /* Reject truncated & bogus headers */
        CHECK(!mcode_android_decode_screencap(raw, 12, &rgba, &fw, &fh, &dw, &dh));
        write_le32_bytes(raw + 0, 99999);
        CHECK(!mcode_android_decode_screencap(raw, sizeof raw, &rgba, &fw, &fh, &dw, &dh));
    }

    /* 4. Rounded corner parser (Pixel 9, asymmetric foldable, square, absent) */
    {
        const char *p9_dump =
            "  DisplayDeviceInfo{\"Built-in Screen\", 1080 x 2424, roundedCorners "
            "RoundedCorners{[RoundedCorner{position=TopLeft, radius=132, center=Point(132, 132)}, "
            "RoundedCorner{position=TopRight, radius=132, center=Point(948, 132)}, "
            "RoundedCorner{position=BottomRight, radius=132, center=Point(948, 2292)}, "
            "RoundedCorner{position=BottomLeft, radius=132, center=Point(132, 2292)}]}, state ON}\n";
        int cr[4] = { 0 };
        CHECK(mcode_android_parse_rounded_corners(p9_dump, cr));
        CHECK(cr[0] == 132 && cr[1] == 132 && cr[2] == 132 && cr[3] == 132);

        const char *fold_dump =
            "DisplayDeviceInfo{roundedCorners RoundedCorners{["
            "RoundedCorner{position=TopLeft, radius=0}, "
            "RoundedCorner{position=TopRight, radius=120}, "
            "RoundedCorner{position=BottomRight, radius=120}, "
            "RoundedCorner{position=BottomLeft, radius=0}]}}\n";
        CHECK(mcode_android_parse_rounded_corners(fold_dump, cr));
        CHECK(cr[0] == 0 && cr[1] == 120 && cr[2] == 120 && cr[3] == 0);

        const char *sq_dump = "DisplayDeviceInfo{\"Built-in Screen\", 1080 x 1920, state ON}\n";
        CHECK(!mcode_android_parse_rounded_corners(sq_dump, cr));
        CHECK(cr[0] == 0 && cr[1] == 0 && cr[2] == 0 && cr[3] == 0);
    }

    /* 5. Input text escaping */
    {
        char esc[128] = "";
        CHECK(mcode_android_escape_input_text("hello world", esc, sizeof esc));
        CHECK_STR(esc, "hello%sworld");
        CHECK(mcode_android_escape_input_text("a&b;c'd$e", esc, sizeof esc));
        CHECK_STR(esc, "a\\&b\\;c\\'d\\$e");
        CHECK(!mcode_android_escape_input_text("\n\t", esc, sizeof esc));
    }

    /* 6. Logcat line parser (-v time, -v brief, -v threadtime, fallback, banners) */
    {
        mcode_android_log_entry e;
        CHECK(mcode_android_parse_logcat_line(
            "12-22 17:04:01.123 E/AndroidRuntime( 1234): FATAL EXCEPTION: main\r\n", &e));
        CHECK(e.level == 'E');
        CHECK(e.pid == 1234);
        CHECK_STR(e.time_str, "17:04:01.123");
        CHECK_STR(e.tag, "AndroidRuntime");
        CHECK_STR(e.msg, "FATAL EXCEPTION: main");

        CHECK(mcode_android_parse_logcat_line("W/OkHttp(  42): Slow response 820ms", &e));
        CHECK(e.level == 'W');
        CHECK(e.pid == 42);
        CHECK_STR(e.time_str, "");
        CHECK_STR(e.tag, "OkHttp");
        CHECK_STR(e.msg, "Slow response 820ms");

        CHECK(mcode_android_parse_logcat_line(
            "12-22 17:04:02.456  1024  2048 I ActivityTaskManager: Displayed com.demo/.Main", &e));
        CHECK(e.level == 'I');
        CHECK(e.pid == 1024);
        CHECK_STR(e.time_str, "17:04:02.456");
        CHECK_STR(e.tag, "ActivityTaskManager");
        CHECK_STR(e.msg, "Displayed com.demo/.Main");

        CHECK(mcode_android_parse_pid_list("4821\n") == 4821);
        CHECK(mcode_android_parse_pid_list("5910 4821\r\n") == 4821);
        CHECK(mcode_android_parse_pid_list("  ") == 0);
        CHECK(mcode_android_parse_pid_list("not found\n") == 0);

        CHECK(mcode_android_parse_logcat_line("plain raw diagnostic message", &e));
        CHECK(e.level == 'I');
        CHECK_STR(e.tag, "");
        CHECK_STR(e.msg, "plain raw diagnostic message");

        CHECK(!mcode_android_parse_logcat_line("--------- beginning of main\n", &e));
        CHECK(!mcode_android_parse_logcat_line("   \r\n", &e));
    }

    /* 7. System image discovery & direct AVD creation (cross-platform) */
    {
        char old_avd_home[1024] = "";
        const char *eah = getenv("MCODE_ANDROID_AVD_HOME");
        if (eah) snprintf(old_avd_home, sizeof old_avd_home, "%s", eah);

        char tdir[MCODE_PATH_MAX];
        make_temp_dir(tdir, sizeof tdir, "avdgen");
        char sdk_dir[MCODE_PATH_MAX], avd_home[MCODE_PATH_MAX];
        snprintf(sdk_dir, sizeof sdk_dir, "%s/sdk", tdir);
        snprintf(avd_home, sizeof avd_home, "%s/avds", tdir);

        char img1_dir[MCODE_PATH_MAX], img2_dir[MCODE_PATH_MAX], skin_dir[MCODE_PATH_MAX];
        snprintf(img1_dir, sizeof img1_dir, "%s/system-images/android-35/google_apis_playstore/arm64-v8a", sdk_dir);
        snprintf(img2_dir, sizeof img2_dir, "%s/system-images/android-34/google_apis/x86_64", sdk_dir);
        snprintf(skin_dir, sizeof skin_dir, "%s/skins/pixel_9", sdk_dir);
        android_test_write_file(img1_dir, "system.img", "dummy");
        android_test_write_file(img2_dir, "source.properties", "Pkg.Revision=1\n");
        android_test_write_file(skin_dir, "layout", "corner_radius 132\n");

        mcode_android_sysimg imgs[8];
        int sc = mcode_android_list_sysimgs(sdk_dir, imgs, 8);
        CHECK(sc == 2);
        if (sc == 2) {
            bool found35 = false, found34 = false;
            for (int i = 0; i < sc; ++i) {
                if (strcmp(imgs[i].api, "android-35") == 0) {
                    found35 = true;
                    CHECK(imgs[i].has_playstore);
                    CHECK_STR(imgs[i].abi, "arm64-v8a");
                    CHECK(strstr(imgs[i].label, "API 35") != NULL);
                    CHECK(strstr(imgs[i].label, "Google Play") != NULL);
                } else if (strcmp(imgs[i].api, "android-34") == 0) {
                    found34 = true;
                    CHECK(!imgs[i].has_playstore);
                    CHECK_STR(imgs[i].abi, "x86_64");
                }
            }
            CHECK(found35 && found34);

            android_test_setenv("MCODE_ANDROID_AVD_HOME", avd_home);
            char err[256] = "", created_id[128] = "";
            CHECK(!mcode_android_create_avd(NULL, sdk_dir, "   ", &imgs[0], 0, created_id, sizeof created_id, err, sizeof err));
            CHECK(!mcode_android_create_avd(NULL, sdk_dir, "../bad", &imgs[0], 0, created_id, sizeof created_id, err, sizeof err));
            CHECK(mcode_android_create_avd(NULL, sdk_dir, "My Pixel 9", &imgs[0], 0, created_id, sizeof created_id, err, sizeof err));
            CHECK_STR(created_id, "My_Pixel_9");

            /* Verify duplicate rejection */
            CHECK(!mcode_android_create_avd(NULL, sdk_dir, "My Pixel 9", &imgs[0], 0, created_id, sizeof created_id, err, sizeof err));
            CHECK(strstr(err, "already exists") != NULL);

            /* Verify written .ini and config.ini contents */
            char ini_f[MCODE_PATH_MAX], cfg_f[MCODE_PATH_MAX];
            snprintf(ini_f, sizeof ini_f, "%s/My_Pixel_9.ini", avd_home);
            snprintf(cfg_f, sizeof cfg_f, "%s/My_Pixel_9.avd/config.ini", avd_home);
            FILE *f1 = fopen(ini_f, "rb");
            CHECK(f1 != NULL);
            if (f1) {
                char buf[1024] = "";
                size_t n = fread(buf, 1, sizeof(buf) - 1, f1);
                buf[n] = '\0';
                fclose(f1);
                CHECK(strstr(buf, "path.rel=avd/My_Pixel_9.avd") != NULL);
                CHECK(strstr(buf, "target=") != NULL);
            }
            FILE *f2 = fopen(cfg_f, "rb");
            CHECK(f2 != NULL);
            if (f2) {
                char buf[2048] = "";
                size_t n = fread(buf, 1, sizeof(buf) - 1, f2);
                buf[n] = '\0';
                fclose(f2);
                CHECK(strstr(buf, "AvdId=My_Pixel_9") != NULL);
                CHECK(strstr(buf, "hw.lcd.width=1080") != NULL);
                CHECK(strstr(buf, "hw.lcd.height=2424") != NULL);
                CHECK(strstr(buf, "skin.name=pixel_9") != NULL);
                CHECK(strstr(buf, "image.sysdir.1=system-images/") != NULL);
            }
        }
        android_test_setenv("MCODE_ANDROID_AVD_HOME", old_avd_home[0] ? old_avd_home : NULL);
    }

    /* 8. Custom SDK tool resolution, disabled override, mock adb/emulator + APK install + logcat */
    {
        char old_adb[1024] = "", old_emu[1024] = "", old_gdir[1024] = "";
        const char *ea = getenv("MCODE_ANDROID_ADB");
        const char *ee = getenv("MCODE_ANDROID_EMULATOR");
        const char *eg = getenv("MCODE_ANDROID_GRPC_DIR");
        if (ea) snprintf(old_adb, sizeof old_adb, "%s", ea);
        if (ee) snprintf(old_emu, sizeof old_emu, "%s", ee);
        if (eg) snprintf(old_gdir, sizeof old_gdir, "%s", eg);

        android_test_setenv("MCODE_ANDROID_ADB", "__disabled__");
        android_test_setenv("MCODE_ANDROID_EMULATOR", "__disabled__");
        android_test_setenv("MCODE_ANDROID_GRPC_DIR", "__disabled__");
        char pa[1024] = "", pe[1024] = "";
        CHECK(!mcode_android_resolve_tools(pa, sizeof pa, pe, sizeof pe));
        CHECK(pa[0] == '\0' && pe[0] == '\0');

#ifndef _WIN32
        /* Custom SDK path takes precedence over defaults when env overrides are unset */
        {
            char cdir[MCODE_PATH_MAX];
            make_temp_dir(cdir, sizeof cdir, "csdk");
            char c_pt[MCODE_PATH_MAX], c_ed[MCODE_PATH_MAX];
            char c_adb[MCODE_PATH_MAX], c_emu[MCODE_PATH_MAX];
            snprintf(c_pt, sizeof c_pt, "%s/platform-tools", cdir);
            snprintf(c_ed, sizeof c_ed, "%s/emulator", cdir);
            snprintf(c_adb, sizeof c_adb, "%s/adb", c_pt);
            snprintf(c_emu, sizeof c_emu, "%s/emulator", c_ed);
            android_test_write_file(c_pt, "adb", "#!/bin/sh\nexit 0\n");
            android_test_write_file(c_ed, "emulator", "#!/bin/sh\nexit 0\n");
            chmod(c_adb, 0755);
            chmod(c_emu, 0755);
            android_test_setenv("MCODE_ANDROID_ADB", NULL);
            android_test_setenv("MCODE_ANDROID_EMULATOR", NULL);
            char ra[1024] = "", re[1024] = "", rroot[1024] = "";
            CHECK(mcode_android_resolve_tools_ex(cdir, ra, sizeof ra, re, sizeof re, rroot, sizeof rroot));
            CHECK_STR(ra, c_adb);
            CHECK_STR(re, c_emu);
            CHECK_STR(rroot, cdir);
        }

        char tdir[MCODE_PATH_MAX];
        make_temp_dir(tdir, sizeof tdir, "android");
        char raw_path[MCODE_PATH_MAX], log_path[MCODE_PATH_MAX];
        char adb_path[MCODE_PATH_MAX], emu_path[MCODE_PATH_MAX];
        char ok_apk[MCODE_PATH_MAX], bad_apk[MCODE_PATH_MAX];
        char multi_xapk[MCODE_PATH_MAX], single_xapk[MCODE_PATH_MAX];
        char empty_xapk[MCODE_PATH_MAX], evil_xapk[MCODE_PATH_MAX];
        char media_img[MCODE_PATH_MAX], media_vid[MCODE_PATH_MAX];
        char media_aud[MCODE_PATH_MAX], media_fail[MCODE_PATH_MAX], media_missing[MCODE_PATH_MAX];
        snprintf(raw_path, sizeof raw_path, "%s/frame.raw", tdir);
        snprintf(log_path, sizeof log_path, "%s/adb.log", tdir);
        snprintf(adb_path, sizeof adb_path, "%s/mock_adb.sh", tdir);
        snprintf(emu_path, sizeof emu_path, "%s/mock_emu.sh", tdir);
        snprintf(ok_apk, sizeof ok_apk, "%s/app-debug.apk", tdir);
        snprintf(bad_apk, sizeof bad_apk, "%s/bad-app.apk", tdir);
        snprintf(multi_xapk, sizeof multi_xapk, "%s/demo-game.xapk", tdir);
        snprintf(single_xapk, sizeof single_xapk, "%s/simple-app.xapk", tdir);
        snprintf(empty_xapk, sizeof empty_xapk, "%s/empty.xapk", tdir);
        snprintf(evil_xapk, sizeof evil_xapk, "%s/evil.xapk", tdir);
        snprintf(media_img, sizeof media_img, "%s/sample photo.png", tdir);
        snprintf(media_vid, sizeof media_vid, "%s/clip.mp4", tdir);
        snprintf(media_aud, sizeof media_aud, "%s/song.mp3", tdir);
        snprintf(media_fail, sizeof media_fail, "%s/fail-push.png", tdir);
        snprintf(media_missing, sizeof media_missing, "%s/missing.mp4", tdir);
        android_test_write_file(tdir, "app-debug.apk", "PK\x03\x04");
        android_test_write_file(tdir, "bad-app.apk", "PK\x03\x04");
        android_test_write_file(tdir, "sample photo.png", "PNGDATA");
        android_test_write_file(tdir, "clip.mp4", "MP4DATA");
        android_test_write_file(tdir, "song.mp3", "MP3DATA");
        android_test_write_file(tdir, "fail-push.png", "BADPNG");
        {
            const char *mjson =
                "{\"xapk_version\":2,\"package_name\":\"com.demo.game\","
                "\"split_apks\":["
                "{\"file\":\"config.x86_64.apk\",\"id\":\"config.x86_64\"},"
                "{\"file\":\"config.arm64_v8a.apk\",\"id\":\"config.arm64_v8a\"},"
                "{\"file\":\"com.demo.game.apk\",\"id\":\"base\"}],"
                "\"expansions\":[{"
                "\"file\":\"Android/obb/com.demo.game/main.1.com.demo.game.obb\","
                "\"install_path\":\"Android/obb/com.demo.game/main.1.com.demo.game.obb\"}]}";
            const test_zip_entry z1[] = {
                { "manifest.json", mjson, strlen(mjson) },
                { "com.demo.game.apk", "PK\x03\x04" "base", 8 },
                { "config.arm64_v8a.apk", "PK\x03\x04" "arm64", 9 },
                { "config.x86_64.apk", "PK\x03\x04" "x86", 7 },
                { "Android/obb/com.demo.game/main.1.com.demo.game.obb", "OBBDATA", 7 },
            };
            CHECK(write_test_zip(multi_xapk, z1, (int)(sizeof z1 / sizeof z1[0])));

            const test_zip_entry z2[] = {
                { "standalone.apk", "PK\x03\x04" "one", 7 },
            };
            CHECK(write_test_zip(single_xapk, z2, 1));

            const test_zip_entry z3[] = {
                { "readme.txt", "no apks here", 12 },
            };
            CHECK(write_test_zip(empty_xapk, z3, 1));

            const test_zip_entry z4[] = {
                { "../escaped.apk", "evil", 4 },
                { "base.apk", "PK\x03\x04", 4 },
            };
            CHECK(write_test_zip(evil_xapk, z4, 2));
        }

        /* Write a valid 64x128 RGBA raw screencap */
        size_t rsz = 16 + 64 * 128 * 4;
        unsigned char *rbuf = (unsigned char *)calloc(1, rsz);
        CHECK(rbuf != NULL);
        if (rbuf) {
            write_le32_bytes(rbuf + 0, 64);
            write_le32_bytes(rbuf + 4, 128);
            write_le32_bytes(rbuf + 8, 1);
            for (size_t p = 16; p < rsz; p += 4) {
                rbuf[p] = 40; rbuf[p + 1] = 160; rbuf[p + 2] = 220; rbuf[p + 3] = 255;
            }
            FILE *rf = fopen(raw_path, "wb");
            CHECK(rf != NULL);
            if (rf) {
                CHECK(fwrite(rbuf, 1, rsz, rf) == rsz);
                fclose(rf);
            }
            free(rbuf);
        }

        FILE *af = fopen(adb_path, "wb");
        CHECK(af != NULL);
        if (af) {
            fprintf(af,
                    "#!/bin/sh\n"
                    "if [ \"$1\" = \"devices\" ]; then\n"
                    "  printf 'List of devices attached\\nemulator-5554\\tdevice model:sdk_gphone64_arm64\\n'\n"
                    "  exit 0\n"
                    "fi\n"
                    "if [ \"$3\" = \"emu\" ] && [ \"$4\" = \"avd\" ]; then\n"
                    "  printf 'Pixel_10a\\nOK\\n'\n"
                    "  exit 0\n"
                    "fi\n"
                    "if [ \"$3\" = \"exec-out\" ] && [ \"$4\" = \"screencap\" ]; then\n"
                    "  cat '%s'\n"
                    "  exit 0\n"
                    "fi\n"
                    "if [ \"$3\" = \"shell\" ] && [ \"$4\" = \"getprop\" ]; then\n"
                    "  printf 'arm64-v8a,armeabi-v7a,armeabi\\n'\n"
                    "  exit 0\n"
                    "fi\n"
                    "if [ \"$3\" = \"install\" ]; then\n"
                    "  echo \"$@\" >> '%s'\n"
                    "  case \"$5\" in\n"
                    "    *bad-app.apk) printf 'Failure [INSTALL_FAILED_VERSION_DOWNGRADE]\\n'; exit 1 ;;\n"
                    "    *) printf 'Performing Streamed Install\\nSuccess\\n'; exit 0 ;;\n"
                    "  esac\n"
                    "fi\n"
                    "if [ \"$3\" = \"install-multiple\" ]; then\n"
                    "  echo \"$@\" >> '%s'\n"
                    "  printf 'Performing Streamed Install\\nSuccess\\n'\n"
                    "  exit 0\n"
                    "fi\n"
                    "if [ \"$3\" = \"push\" ]; then\n"
                    "  echo \"$@\" >> '%s'\n"
                    "  case \"$4\" in\n"
                    "    *fail-push.png) printf 'adb: error: failed to copy file\\n'; exit 1 ;;\n"
                    "    *) printf '1 file pushed\\n'; exit 0 ;;\n"
                    "  esac\n"
                    "fi\n"
                    "if [ \"$3\" = \"shell\" ] && [ \"$4\" = \"pidof\" ] && [ \"$5\" = \"com.example.mcode\" ]; then\n"
                    "  printf '4242\\n'\n"
                    "  exit 0\n"
                    "fi\n"
                    "if [ \"$3\" = \"logcat\" ]; then\n"
                    "  case \"$*\" in\n"
                    "    *--pid=4242*)\n"
                    "      printf '12-22 17:10:01.100 I/FilteredApp( 4242): App-only line\\n'\n"
                    "      exit 0 ;;\n"
                    "  esac\n"
                    "  printf '12-22 17:10:00.100 I/McodeApp(  42): Booted cleanly\\n'\n"
                    "  printf '12-22 17:10:00.200 W/OkHttp(  42): Retrying request\\n'\n"
                    "  printf '12-22 17:10:00.300 E/AndroidRuntime(  42): NullPointerException\\n'\n"
                    "  exit 0\n"
                    "fi\n"
                    "echo \"$@\" >> '%s'\n"
                    "exit 0\n",
                    raw_path, log_path, log_path, log_path, log_path);
            fclose(af);
            chmod(adb_path, 0755);
        }

        FILE *ef = fopen(emu_path, "wb");
        CHECK(ef != NULL);
        if (ef) {
            fprintf(ef, "#!/bin/sh\nif [ \"$1\" = \"-list-avds\" ]; then printf 'Pixel_10a\\n'; fi\n");
            fclose(ef);
            chmod(emu_path, 0755);
        }

        android_test_setenv("MCODE_ANDROID_ADB", adb_path);
        android_test_setenv("MCODE_ANDROID_EMULATOR", emu_path);

        mcode_android_mgr *mgr = mcode_android_create();
        CHECK(mgr != NULL);
        if (mgr) {
            mcode_android_set_active(mgr, true);
            mcode_android_refresh(mgr);
            mcode_android_snapshot *snap = (mcode_android_snapshot *)calloc(1, sizeof *snap);
            CHECK(snap != NULL);
            bool got_frame = false;
            for (int i = 0; i < 160 && snap; ++i) {
                mcode_android_get_snapshot(mgr, snap);
                if (snap->connected && snap->has_frame && snap->device_w == 64 && snap->device_h == 128) {
                    got_frame = true;
                    break;
                }
                remote_test_sleep_ms(25);
            }
            CHECK(got_frame);
            if (snap && got_frame) {
                CHECK(snap->device_count == 1);
                CHECK_STR(snap->devices[0].avd_name, "Pixel_10a");
                CHECK_STR(snap->devices[0].model, "Pixel 10a");
                CHECK(snap->avd_count == 1);
                unsigned char *cpy = NULL;
                int cw = 0, ch = 0, dw = 0, dh = 0;
                uint64_t gen = 0;
                CHECK(mcode_android_copy_frame(mgr, 0, &cpy, &cw, &ch, &dw, &dh, &gen));
                CHECK(cpy != NULL && cw == 64 && ch == 128 && dw == 64 && dh == 128 && gen > 0);
                CHECK(!mcode_android_copy_frame(mgr, gen, &cpy, &cw, &ch, &dw, &dh, &gen));
                free(cpy);
            }
            free(snap);

            mcode_android_send_tap(mgr, 32, 64);
            mcode_android_send_swipe(mgr, 10, 100, 10, 20, 180);
            mcode_android_send_keyevent(mgr, 4);
            mcode_android_send_text(mgr, "ok test");
            mcode_android_toggle_rotation(mgr);

            bool saw_all = false;
            for (int i = 0; i < 160; ++i) {
                FILE *lf = fopen(log_path, "rb");
                if (lf) {
                    char lbuf[2048] = "";
                    size_t n = fread(lbuf, 1, sizeof(lbuf) - 1, lf);
                    lbuf[n] = '\0';
                    fclose(lf);
                    if (strstr(lbuf, "input tap 32 64") &&
                        strstr(lbuf, "input swipe 10 100 10 20 180") &&
                        strstr(lbuf, "input keyevent 4") &&
                        strstr(lbuf, "input text ok%stest") &&
                        strstr(lbuf, "user_rotation 1")) {
                        saw_all = true;
                        break;
                    }
                }
                remote_test_sleep_ms(25);
            }
            CHECK(saw_all);

            /* Async APK installation: success + failure reporting */
            {
                mcode_android_snapshot *asnap = (mcode_android_snapshot *)calloc(1, sizeof *asnap);
                CHECK(asnap != NULL);
                if (asnap) {
                    mcode_android_get_snapshot(mgr, asnap);
                    uint64_t seq0 = asnap->apk_status_seq;
                    CHECK(mcode_android_install_apk(mgr, ok_apk));
                    bool done_ok = false;
                    for (int i = 0; i < 160; ++i) {
                        mcode_android_get_snapshot(mgr, asnap);
                        if (asnap->apk_status_seq > seq0 && !asnap->apk_installing) {
                            done_ok = true;
                            break;
                        }
                        remote_test_sleep_ms(20);
                    }
                    CHECK(done_ok && asnap->apk_status_ok);
                    CHECK(strstr(asnap->apk_status, "app-debug.apk") != NULL);

                    uint64_t seq1 = asnap->apk_status_seq;
                    CHECK(mcode_android_install_apk(mgr, bad_apk));
                    bool done_fail = false;
                    for (int i = 0; i < 160; ++i) {
                        mcode_android_get_snapshot(mgr, asnap);
                        if (asnap->apk_status_seq > seq1 && !asnap->apk_installing) {
                            done_fail = true;
                            break;
                        }
                        remote_test_sleep_ms(20);
                    }
                    CHECK(done_fail && !asnap->apk_status_ok);
                    CHECK(strstr(asnap->apk_status, "INSTALL_FAILED_VERSION_DOWNGRADE") != NULL);

                    /* XAPK with manifest, multi-ABI split APKs + OBB expansion */
                    uint64_t seq2 = asnap->apk_status_seq;
                    CHECK(mcode_android_install_apk(mgr, multi_xapk));
                    bool done_xapk = false;
                    for (int i = 0; i < 200; ++i) {
                        mcode_android_get_snapshot(mgr, asnap);
                        if (asnap->apk_status_seq > seq2 && !asnap->apk_installing) {
                            done_xapk = true;
                            break;
                        }
                        remote_test_sleep_ms(20);
                    }
                    CHECK(done_xapk && asnap->apk_status_ok);
                    CHECK(strstr(asnap->apk_status, "demo-game.xapk") != NULL);
                    {
                        FILE *lf = fopen(log_path, "rb");
                        CHECK(lf != NULL);
                        if (lf) {
                            char lbuf[8192] = "";
                            size_t n = fread(lbuf, 1, sizeof(lbuf) - 1, lf);
                            lbuf[n] = '\0';
                            fclose(lf);
                            const char *im = strstr(lbuf, "install-multiple -r ");
                            CHECK(im != NULL);
                            if (im) {
                                const char *eol = strchr(im, '\n');
                                char line[2048];
                                size_t ll = eol ? (size_t)(eol - im) : strlen(im);
                                if (ll >= sizeof line) ll = sizeof(line) - 1;
                                memcpy(line, im, ll);
                                line[ll] = '\0';
                                /* Base APK comes first, arm64 split kept, x86_64 split filtered out */
                                const char *p_base = strstr(line, "com.demo.game.apk");
                                const char *p_arm = strstr(line, "config.arm64_v8a.apk");
                                CHECK(p_base != NULL && p_arm != NULL && p_base < p_arm);
                                CHECK(strstr(line, "config.x86_64.apk") == NULL);
                            }
                            CHECK(strstr(lbuf, "mkdir -p /sdcard/Android/obb/com.demo.game") != NULL);
                            CHECK(strstr(lbuf, "/sdcard/Android/obb/com.demo.game/main.1.com.demo.game.obb") != NULL);
                        }
                    }

                    /* Manifest-less single-APK XAPK falls back to scan + adb install -r */
                    uint64_t seq3 = asnap->apk_status_seq;
                    CHECK(mcode_android_install_apk(mgr, single_xapk));
                    bool done_single = false;
                    for (int i = 0; i < 200; ++i) {
                        mcode_android_get_snapshot(mgr, asnap);
                        if (asnap->apk_status_seq > seq3 && !asnap->apk_installing) {
                            done_single = true;
                            break;
                        }
                        remote_test_sleep_ms(20);
                    }
                    CHECK(done_single && asnap->apk_status_ok);
                    CHECK(strstr(asnap->apk_status, "simple-app.xapk") != NULL);

                    /* XAPK containing no APK files fails cleanly */
                    uint64_t seq4 = asnap->apk_status_seq;
                    CHECK(mcode_android_install_apk(mgr, empty_xapk));
                    bool done_empty = false;
                    for (int i = 0; i < 200; ++i) {
                        mcode_android_get_snapshot(mgr, asnap);
                        if (asnap->apk_status_seq > seq4 && !asnap->apk_installing) {
                            done_empty = true;
                            break;
                        }
                        remote_test_sleep_ms(20);
                    }
                    CHECK(done_empty && !asnap->apk_status_ok);
                    CHECK(strstr(asnap->apk_status, "No APK files found") != NULL);

                    /* XAPK with path traversal entry is rejected cleanly */
                    uint64_t seq5 = asnap->apk_status_seq;
                    CHECK(mcode_android_install_apk(mgr, evil_xapk));
                    bool done_evil = false;
                    for (int i = 0; i < 200; ++i) {
                        mcode_android_get_snapshot(mgr, asnap);
                        if (asnap->apk_status_seq > seq5 && !asnap->apk_installing) {
                            done_evil = true;
                            break;
                        }
                        remote_test_sleep_ms(20);
                    }
                    CHECK(done_evil && !asnap->apk_status_ok);
                    CHECK(strstr(asnap->apk_status, "unsafe path") != NULL);

                    /* Async media push: single image with spaces, multi-type batch, push failure, missing file */
                    {
                        const char *bad_list[1] = { "notes.txt" };
                        CHECK(!mcode_android_push_media(mgr, bad_list, 1));
                    }

                    uint64_t seq6 = asnap->apk_status_seq;
                    {
                        const char *one_img[1] = { media_img };
                        CHECK(mcode_android_push_media(mgr, one_img, 1));
                    }
                    bool done_img = false;
                    for (int i = 0; i < 200; ++i) {
                        mcode_android_get_snapshot(mgr, asnap);
                        if (asnap->apk_status_seq > seq6 && !asnap->media_copying) {
                            done_img = true;
                            break;
                        }
                        remote_test_sleep_ms(20);
                    }
                    CHECK(done_img && asnap->apk_status_ok);
                    CHECK_STR(asnap->apk_status, "Copied sample photo.png to Pictures.");

                    uint64_t seq7 = asnap->apk_status_seq;
                    {
                        const char *batch[3] = { media_img, media_vid, media_aud };
                        CHECK(mcode_android_push_media(mgr, batch, 3));
                    }
                    bool done_batch = false;
                    for (int i = 0; i < 200; ++i) {
                        mcode_android_get_snapshot(mgr, asnap);
                        if (asnap->apk_status_seq > seq7 && !asnap->media_copying) {
                            done_batch = true;
                            break;
                        }
                        remote_test_sleep_ms(20);
                    }
                    CHECK(done_batch && asnap->apk_status_ok);
                    CHECK_STR(asnap->apk_status, "Copied 3 files to Android storage.");
                    {
                        FILE *lf = fopen(log_path, "rb");
                        CHECK(lf != NULL);
                        if (lf) {
                            char lbuf[16384] = "";
                            size_t n = fread(lbuf, 1, sizeof(lbuf) - 1, lf);
                            lbuf[n] = '\0';
                            fclose(lf);
                            CHECK(strstr(lbuf, "mkdir -p /sdcard/Pictures") != NULL);
                            CHECK(strstr(lbuf, "mkdir -p /sdcard/Movies") != NULL);
                            CHECK(strstr(lbuf, "mkdir -p /sdcard/Music") != NULL);
                            CHECK(strstr(lbuf, "/sdcard/Pictures/sample photo.png") != NULL);
                            CHECK(strstr(lbuf, "/sdcard/Movies/clip.mp4") != NULL);
                            CHECK(strstr(lbuf, "/sdcard/Music/song.mp3") != NULL);
                            CHECK(strstr(lbuf, "scan_volume --arg external_primary") != NULL);
                        }
                    }

                    uint64_t seq8 = asnap->apk_status_seq;
                    {
                        const char *fail_list[1] = { media_fail };
                        CHECK(mcode_android_push_media(mgr, fail_list, 1));
                    }
                    bool done_mfail = false;
                    for (int i = 0; i < 200; ++i) {
                        mcode_android_get_snapshot(mgr, asnap);
                        if (asnap->apk_status_seq > seq8 && !asnap->media_copying) {
                            done_mfail = true;
                            break;
                        }
                        remote_test_sleep_ms(20);
                    }
                    CHECK(done_mfail && !asnap->apk_status_ok);
                    CHECK(strstr(asnap->apk_status, "failed to copy") != NULL);

                    uint64_t seq9 = asnap->apk_status_seq;
                    {
                        const char *miss_list[1] = { media_missing };
                        CHECK(mcode_android_push_media(mgr, miss_list, 1));
                    }
                    bool done_mmiss = false;
                    for (int i = 0; i < 200; ++i) {
                        mcode_android_get_snapshot(mgr, asnap);
                        if (asnap->apk_status_seq > seq9 && !asnap->media_copying) {
                            done_mmiss = true;
                            break;
                        }
                        remote_test_sleep_ms(20);
                    }
                    CHECK(done_mmiss && !asnap->apk_status_ok);
                    CHECK(strstr(asnap->apk_status, "File not found") != NULL);

                    free(asnap);
                }
            }

            /* Live Logcat streaming + copy + clear */
            {
                mcode_android_set_logcat_enabled(mgr, true);
                mcode_android_log_entry *logs = (mcode_android_log_entry *)calloc(
                    16, sizeof *logs);
                CHECK(logs != NULL);
                int lc = 0;
                uint64_t lgen = 0;
                for (int i = 0; i < 160 && logs; ++i) {
                    lc = mcode_android_copy_logcat(mgr, logs, 16, &lgen);
                    if (lc >= 3) break;
                    remote_test_sleep_ms(25);
                }
                CHECK(lc >= 3);
                if (lc >= 3 && logs) {
                    CHECK(logs[0].level == 'I');
                    CHECK_STR(logs[0].tag, "McodeApp");
                    CHECK(logs[1].level == 'W');
                    CHECK(logs[2].level == 'E');
                    CHECK_STR(logs[2].tag, "AndroidRuntime");
                }
                mcode_android_set_logcat_paused(mgr, true);
                mcode_android_clear_logcat(mgr);
                CHECK(mcode_android_copy_logcat(mgr, logs, 16, &lgen) == 0);

                /* Filtering logcat by app resolves PID via pidof and streams --pid=<pid> */
                mcode_android_set_logcat_paused(mgr, false);
                mcode_android_set_logcat_app(mgr, "com.example.mcode");
                int flc = 0;
                for (int i = 0; i < 160 && logs; ++i) {
                    flc = mcode_android_copy_logcat(mgr, logs, 16, &lgen);
                    if (flc >= 1 && strcmp(logs[0].tag, "FilteredApp") == 0) break;
                    remote_test_sleep_ms(25);
                }
                CHECK(flc >= 1);
                if (flc >= 1 && logs) {
                    CHECK_STR(logs[0].tag, "FilteredApp");
                    CHECK(logs[0].pid == 4242);
                }
                mcode_android_snapshot *lsnap = (mcode_android_snapshot *)calloc(1, sizeof *lsnap);
                CHECK(lsnap != NULL);
                if (lsnap) {
                    mcode_android_get_snapshot(mgr, lsnap);
                    CHECK_STR(lsnap->logcat_app_id, "com.example.mcode");
                    CHECK(lsnap->logcat_app_pid == 4242);
                    /* Clearing app filter restores unfiltered stream */
                    mcode_android_set_logcat_app(mgr, "");
                    mcode_android_get_snapshot(mgr, lsnap);
                    CHECK_STR(lsnap->logcat_app_id, "");
                    CHECK(lsnap->logcat_app_pid == 0);
                    free(lsnap);
                }
                mcode_android_set_logcat_enabled(mgr, false);
                free(logs);
            }

            mcode_android_destroy(mgr);
        }
#endif

        android_test_setenv("MCODE_ANDROID_ADB", old_adb[0] ? old_adb : NULL);
        android_test_setenv("MCODE_ANDROID_EMULATOR", old_emu[0] ? old_emu : NULL);
        android_test_setenv("MCODE_ANDROID_GRPC_DIR", old_gdir[0] ? old_gdir : NULL);
    }
}

typedef struct {
    mcode_sock listen_fd;
    mcode_mutex mu;
    bool saw_preface;
    bool saw_settings_ack;
    bool saw_ping_ack;
    int input_msgs;
    bool saw_touch_down;
    bool saw_touch_up;
    bool saw_key_goback;
    bool saw_text_hello;
    bool saw_rotate;
    bool saw_shutdown;
    bool saw_terminate;
    bool stop;
} mock_grpc_srv;

static bool srv_write_all(mcode_sock fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t sent = 0;
    while (sent < len) {
#ifdef _WIN32
        int n = send((SOCKET)fd, (const char *)(p + sent), (int)(len - sent), 0);
#else
        ssize_t n = send(fd, p + sent, len - sent, 0);
#endif
        if (n <= 0) return false;
        sent += (size_t)n;
    }
    return true;
}

static bool srv_read_exact(mcode_sock fd, void *buf, size_t len) {
    unsigned char *p = (unsigned char *)buf;
    size_t got = 0;
    while (got < len) {
#ifdef _WIN32
        int n = recv((SOCKET)fd, (char *)(p + got), (int)(len - got), 0);
#else
        ssize_t n = recv(fd, p + got, len - got, 0);
#endif
        if (n <= 0) return false;
        got += (size_t)n;
    }
    return true;
}

static bool srv_send_h2(mcode_sock fd, uint8_t type, uint8_t flags, uint32_t sid,
                        const void *pay, uint32_t len) {
    unsigned char hdr[9];
    hdr[0] = (unsigned char)((len >> 16) & 0xFFu);
    hdr[1] = (unsigned char)((len >> 8) & 0xFFu);
    hdr[2] = (unsigned char)(len & 0xFFu);
    hdr[3] = type;
    hdr[4] = flags;
    hdr[5] = (unsigned char)((sid >> 24) & 0x7Fu);
    hdr[6] = (unsigned char)((sid >> 16) & 0xFFu);
    hdr[7] = (unsigned char)((sid >> 8) & 0xFFu);
    hdr[8] = (unsigned char)(sid & 0xFFu);
    return srv_write_all(fd, hdr, 9) && (len == 0 || srv_write_all(fd, pay, len));
}

static bool srv_send_grpc_msg(mcode_sock fd, uint32_t sid, const unsigned char *pb,
                              uint32_t pb_len, bool end_stream) {
    unsigned char *buf = (unsigned char *)malloc(5 + (size_t)pb_len);
    if (!buf) return false;
    buf[0] = 0;
    buf[1] = (unsigned char)((pb_len >> 24) & 0xFFu);
    buf[2] = (unsigned char)((pb_len >> 16) & 0xFFu);
    buf[3] = (unsigned char)((pb_len >> 8) & 0xFFu);
    buf[4] = (unsigned char)(pb_len & 0xFFu);
    if (pb_len > 0) memcpy(buf + 5, pb, pb_len);
    bool ok = srv_send_h2(fd, 0x00, end_stream ? 0x01 : 0x00, sid, buf, 5 + pb_len);
    free(buf);
    return ok;
}

static bool buf_contains_str(const unsigned char *buf, size_t len, const char *lit) {
    size_t n = strlen(lit);
    if (n == 0 || n > len) return false;
    for (size_t i = 0; i + n <= len; ++i) {
        if (memcmp(buf + i, lit, n) == 0) return true;
    }
    return false;
}

static void *mock_grpc_conn_handler(void *arg) {
    void **pair = (void **)arg;
    mock_grpc_srv *s = (mock_grpc_srv *)pair[0];
    mcode_sock fd = *(mcode_sock *)pair[1];
    free(pair[1]);
    free(pair);

    char preface[24];
    if (!srv_read_exact(fd, preface, 24) || memcmp(preface, "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n", 24) != 0) {
        mcode_net_close(fd);
        return NULL;
    }
    mcode_mutex_lock(&s->mu);
    s->saw_preface = true;
    mcode_mutex_unlock(&s->mu);

    /* Send server SETTINGS + PING to verify client protocol ACKs */
    static const unsigned char ping_pay[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    (void)srv_send_h2(fd, 0x04, 0x00, 0, NULL, 0);
    (void)srv_send_h2(fd, 0x06, 0x00, 0, ping_pay, 8);

    char cur_path[256] = "";
    for (;;) {
        unsigned char hdr[9];
        if (!srv_read_exact(fd, hdr, 9)) break;
        uint32_t flen = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | (uint32_t)hdr[2];
        uint8_t ftype = hdr[3], flags = hdr[4];
        uint32_t sid = (((uint32_t)hdr[5] & 0x7Fu) << 24) | ((uint32_t)hdr[6] << 16) |
                       ((uint32_t)hdr[7] << 8) | (uint32_t)hdr[8];
        unsigned char *pay = flen > 0 ? (unsigned char *)malloc(flen + 1) : NULL;
        if (flen > 0 && (!pay || !srv_read_exact(fd, pay, flen))) {
            free(pay);
            break;
        }
        if (pay) pay[flen] = '\0';

        if (ftype == 0x04 && (flags & 0x01)) {
            mcode_mutex_lock(&s->mu); s->saw_settings_ack = true; mcode_mutex_unlock(&s->mu);
        } else if (ftype == 0x06 && (flags & 0x01)) {
            mcode_mutex_lock(&s->mu); s->saw_ping_ack = true; mcode_mutex_unlock(&s->mu);
        } else if (ftype == 0x01 && pay) {
            /* Extract raw ASCII RPC method substring from uncompressed HPACK headers */
            cur_path[0] = '\0';
            for (uint32_t i = 0; i < flen; ++i) {
                if (pay[i] == '/' && i + 10 < flen &&
                    memcmp(pay + i, "/android.", 9) == 0) {
                    size_t w = 0;
                    while (i + w < flen && pay[i + w] >= 0x21 && pay[i + w] < 0x7F &&
                           w + 1 < sizeof cur_path) {
                        cur_path[w] = (char)pay[i + w];
                        ++w;
                    }
                    cur_path[w] = '\0';
                    break;
                }
            }
        } else if (ftype == 0x00) {
            static const unsigned char resp_hdr[1] = { 0x88 }; /* :status: 200 */
            if (strstr(cur_path, "getDisplayConfigurations")) {
                /* DisplayConfigurations { displays: [ DisplayConfiguration { w=1080, h=2424 } ] } */
                unsigned char dc[] = { 0x08, 0xb8, 0x08, 0x10, 0xf8, 0x12 }; /* w=1080, h=2424 */
                unsigned char resp[8];
                resp[0] = 0x0a; resp[1] = (unsigned char)sizeof dc;
                memcpy(resp + 2, dc, sizeof dc);
                (void)srv_send_h2(fd, 0x01, 0x04, sid, resp_hdr, 1);
                (void)srv_send_grpc_msg(fd, sid, resp, (uint32_t)(2 + sizeof dc), false);
                (void)srv_send_h2(fd, 0x01, 0x05, sid, resp_hdr, 1);
            } else if (strstr(cur_path, "streamScreenshot")) {
                /* Send 2 tiny 4x2 RGBA8888 Image frames (frame 1 rot=0, frame 2 rot=1) */
                (void)srv_send_h2(fd, 0x01, 0x04, sid, resp_hdr, 1);
                for (int fi = 0; fi < 2; ++fi) {
                    unsigned char fmt_pb[] = {
                        0x08, 0x01,             /* format = RGBA8888 */
                        0x12, 0x02, 0x08, (unsigned char)fi, /* rotation = fi */
                        0x18, 0x04,             /* width = 4 */
                        0x20, 0x02,             /* height = 2 */
                    };
                    unsigned char px[4 * 2 * 4];
                    for (size_t k = 0; k < sizeof px; k += 4) {
                        px[k] = (unsigned char)(fi ? 20 : 220);
                        px[k + 1] = 100; px[k + 2] = 180; px[k + 3] = 255;
                    }
                    unsigned char img_pb[128];
                    size_t p = 0;
                    img_pb[p++] = 0x0a; img_pb[p++] = (unsigned char)sizeof fmt_pb;
                    memcpy(img_pb + p, fmt_pb, sizeof fmt_pb); p += sizeof fmt_pb;
                    img_pb[p++] = 0x22; img_pb[p++] = (unsigned char)sizeof px;
                    memcpy(img_pb + p, px, sizeof px); p += sizeof px;
                    img_pb[p++] = 0x28; img_pb[p++] = (unsigned char)(fi + 1);
                    (void)srv_send_grpc_msg(fd, sid, img_pb, (uint32_t)p, false);
                }
                (void)srv_send_h2(fd, 0x01, 0x05, sid, resp_hdr, 1);
            } else if (strstr(cur_path, "streamInputEvent") && pay && flen >= 5) {
                const unsigned char *pb = pay + 5;
                size_t pbl = flen - 5;
                mcode_mutex_lock(&s->mu);
                s->input_msgs++;
                if (pbl > 2 && pb[0] == 0x12) { /* touch_event */
                    /* pressure=1024 encodes as tag 0x20 0x80 0x08; lift omits field 4 */
                    bool has_pressure = false;
                    for (size_t i = 0; i + 2 < pbl; ++i) {
                        if (pb[i] == 0x20 && pb[i + 1] == 0x80 && pb[i + 2] == 0x08) {
                            has_pressure = true;
                            break;
                        }
                    }
                    if (has_pressure) s->saw_touch_down = true;
                    else s->saw_touch_up = true;
                } else if (pbl > 2 && pb[0] == 0x0a) { /* key_event */
                    if (buf_contains_str(pb, pbl, "GoBack")) s->saw_key_goback = true;
                    if (buf_contains_str(pb, pbl, "hello")) s->saw_text_hello = true;
                }
                mcode_mutex_unlock(&s->mu);
            } else if (strstr(cur_path, "setPhysicalModel")) {
                mcode_mutex_lock(&s->mu); s->saw_rotate = true; mcode_mutex_unlock(&s->mu);
                (void)srv_send_h2(fd, 0x01, 0x05, sid, resp_hdr, 1);
            } else if (strstr(cur_path, "setVmState")) {
                mcode_mutex_lock(&s->mu);
                if (pay && flen >= 7 && pay[5] == 0x08 && pay[6] == 7) s->saw_terminate = true;
                else if (pay && flen >= 7 && pay[5] == 0x08 && pay[6] == 5) s->saw_shutdown = true;
                mcode_mutex_unlock(&s->mu);
                (void)srv_send_h2(fd, 0x01, 0x05, sid, resp_hdr, 1);
            }
        }
        free(pay);
    }
    mcode_net_close(fd);
    return NULL;
}

static void *mock_grpc_accept_loop(void *arg) {
    mock_grpc_srv *s = (mock_grpc_srv *)arg;
    for (;;) {
        mcode_mutex_lock(&s->mu);
        bool stop = s->stop;
        mcode_mutex_unlock(&s->mu);
        if (stop) break;
        bool fatal = false;
        mcode_sock cfd = mcode_net_accept(s->listen_fd, 50, &fatal);
        if (cfd == MCODE_SOCK_INVALID) {
            if (fatal) break;
            continue;
        }
        void **pair = (void **)malloc(2 * sizeof(void *));
        mcode_sock *fdp = (mcode_sock *)malloc(sizeof(mcode_sock));
        if (!pair || !fdp) { free(pair); free(fdp); mcode_net_close(cfd); continue; }
        *fdp = cfd;
        pair[0] = s;
        pair[1] = fdp;
        (void)mcode_thread_create(NULL, mock_grpc_conn_handler, pair);
    }
    return NULL;
}

static void test_android_grpc(void) {
    /* 1. pid_*.ini parser */
    {
        const char *ini =
            "emulator.version=37.3.10.0\r\n"
            "port.serial=5554\r\n"
            "avd.id=Pixel_9\r\n"
            "avd.name=Pixel 9\r\n"
            "grpc.port=8554\r\n"
            "grpc.token=secret-tok-123\r\n";
        mcode_android_grpc_endpoint ep;
        CHECK(mcode_android_grpc_parse_ini(ini, &ep));
        CHECK(ep.port == 8554 && ep.serial_port == 5554);
        CHECK_STR(ep.serial, "emulator-5554");
        CHECK_STR(ep.avd_id, "Pixel_9");
        CHECK_STR(ep.avd_name, "Pixel 9");
        CHECK_STR(ep.token, "secret-tok-123");
    }

    /* 2. Protobuf Image decoder (RGB888 -> RGBA8888 + rotation + rejection of bad payload) */
    {
        unsigned char fmt_pb[] = { 0x08, 0x02, 0x12, 0x02, 0x08, 0x01, 0x18, 0x02, 0x20, 0x01 };
        unsigned char px[] = { 10, 20, 30, 40, 50, 60 };
        unsigned char img_pb[64];
        size_t p = 0;
        img_pb[p++] = 0x0a; img_pb[p++] = (unsigned char)sizeof fmt_pb;
        memcpy(img_pb + p, fmt_pb, sizeof fmt_pb); p += sizeof fmt_pb;
        img_pb[p++] = 0x22; img_pb[p++] = (unsigned char)sizeof px;
        memcpy(img_pb + p, px, sizeof px); p += sizeof px;
        img_pb[p++] = 0x28; img_pb[p++] = 7;

        mcode_android_grpc_frame f;
        CHECK(mcode_android_grpc_decode_image_pb(img_pb, p, &f));
        CHECK(f.rgba != NULL && f.width == 2 && f.height == 1 && f.rotation == 1 && f.seq == 7);
        if (f.rgba) {
            CHECK(f.rgba[0] == 10 && f.rgba[1] == 20 && f.rgba[2] == 30 && f.rgba[3] == 255);
            CHECK(f.rgba[4] == 40 && f.rgba[5] == 50 && f.rgba[6] == 60 && f.rgba[7] == 255);
            free(f.rgba);
        }
        CHECK(!mcode_android_grpc_decode_image_pb(img_pb, 4, &f));
    }

    /* 3. Live loopback HTTP/2 gRPC client <-> mock server test */
#ifndef _WIN32
    if (mcode_net_init()) {
        int port = 0;
        mcode_sock lfd = mcode_net_listen("127.0.0.1", 0, &port, NULL, 0);
        CHECK(lfd != MCODE_SOCK_INVALID && port > 0);
        if (lfd != MCODE_SOCK_INVALID) {
            mock_grpc_srv srv;
            memset(&srv, 0, sizeof srv);
            srv.listen_fd = lfd;
            mcode_mutex_init(&srv.mu);
            mcode_thread_handle th;
            bool started = mcode_thread_create(&th, mock_grpc_accept_loop, &srv);
            CHECK(started);

            /* Display size + screenshot streaming */
            mcode_android_grpc_conn *sc = mcode_android_grpc_connect(port, "tok-abc", 2000);
            CHECK(sc != NULL);
            if (sc) {
                int dw = 0, dh = 0;
                CHECK(mcode_android_grpc_get_display_size(sc, &dw, &dh));
                CHECK(dw == 1080 && dh == 2424);
                CHECK(mcode_android_grpc_start_screenshot_stream(sc, 540, 1200));

                mcode_android_grpc_frame f1, f2;
                CHECK(mcode_android_grpc_read_screenshot(sc, 2000, &f1) == 1);
                CHECK(f1.rgba && f1.width == 4 && f1.height == 2 && f1.rotation == 0 && f1.rgba[0] == 220);
                free(f1.rgba);

                CHECK(mcode_android_grpc_read_screenshot(sc, 2000, &f2) == 1);
                CHECK(f2.rgba && f2.width == 4 && f2.height == 2 && f2.rotation == 1 && f2.rgba[0] == 20);
                free(f2.rgba);
                mcode_android_grpc_close(sc);
            }

            /* Persistent streamInputEvent: touch down -> move -> up + key + text */
            mcode_android_grpc_conn *ic = mcode_android_grpc_connect(port, "tok-abc", 2000);
            CHECK(ic != NULL);
            if (ic) {
                CHECK(mcode_android_grpc_start_input_stream(ic));
                CHECK(mcode_android_grpc_send_touch(ic, 200, 400, 0, 1024));
                CHECK(mcode_android_grpc_send_touch(ic, 200, 200, 0, 1024));
                CHECK(mcode_android_grpc_send_touch(ic, 200, 200, 0, 0));
                CHECK(mcode_android_grpc_send_key(ic, "GoBack"));
                CHECK(mcode_android_grpc_send_text(ic, "hello"));
                remote_test_sleep_ms(60);
                mcode_android_grpc_close(ic);
            }

            /* Unary rotation & VM shutdown / terminate */
            CHECK(mcode_android_grpc_set_rotation(port, "tok-abc", 90.0f));
            CHECK(mcode_android_grpc_shutdown_vm(port, "tok-abc"));
            CHECK(mcode_android_grpc_terminate_vm(port, "tok-abc"));

            for (int i = 0; i < 40; ++i) {
                mcode_mutex_lock(&srv.mu);
                bool done = srv.saw_preface && srv.saw_settings_ack && srv.saw_ping_ack &&
                            srv.saw_touch_down && srv.saw_touch_up &&
                            srv.saw_key_goback && srv.saw_text_hello &&
                            srv.saw_rotate && srv.saw_shutdown && srv.saw_terminate;
                mcode_mutex_unlock(&srv.mu);
                if (done) break;
                remote_test_sleep_ms(25);
            }
            mcode_mutex_lock(&srv.mu);
            CHECK(srv.saw_preface);
            CHECK(srv.saw_settings_ack);
            CHECK(srv.saw_ping_ack);
            CHECK(srv.input_msgs == 5);
            CHECK(srv.saw_touch_down && srv.saw_touch_up);
            CHECK(srv.saw_key_goback && srv.saw_text_hello);
            CHECK(srv.saw_rotate && srv.saw_shutdown && srv.saw_terminate);
            srv.stop = true;
            mcode_mutex_unlock(&srv.mu);

            mcode_net_shutdown(lfd);
            mcode_net_close(lfd);
            if (started) mcode_thread_join(th);
            remote_test_sleep_ms(30);
            mcode_mutex_destroy(&srv.mu);
        }
    }
#endif
}

static void test_utf8_and_save_poison_pill(void) {
    /* 1. UTF-8 validation, boundary-safe truncation, sanitization, and copy helpers */
    CHECK(mcode_utf8_is_valid("hello world", 11));
    const char *valid_mb = "o\xCC\x88nemli \xE2\x80\x94 \xF0\x9F\x9A\x80";
    CHECK(mcode_utf8_is_valid(valid_mb, strlen(valid_mb)));
    CHECK(!mcode_utf8_is_valid("abc\xCC", 4));           /* truncated 2-byte lead */
    CHECK(!mcode_utf8_is_valid("\x80", 1));              /* stray continuation */
    CHECK(!mcode_utf8_is_valid("\xC0\xAF", 2));          /* overlong ASCII */
    CHECK(!mcode_utf8_is_valid("\xED\xA0\x80", 3));      /* UTF-16 surrogate */
    CHECK(!mcode_utf8_is_valid("\xF4\x90\x80\x80", 4));  /* > U+10FFFF */

    /* Exact Turkish NFD path whose byte 91 was 0xCC (lead byte of combining diaeresis o\xCC\x88) */
    const char *nfd_path =
        "/Users/mustafa/Downloads/            your apps yat\xC4\xB1r\xC4\xB1m getirisini optimize "
        "etmek ic\xCC\xA7in o\xCC\x88nemli veri sinyallerine sahip deg\xCC\x86il.pdf";
    size_t nfd_len = strlen(nfd_path);
    CHECK(mcode_utf8_is_valid(nfd_path, nfd_len));
    size_t cut92 = mcode_utf8_truncate_len(nfd_path, 92);
    CHECK(cut92 > 80 && cut92 <= 92);
    CHECK(mcode_utf8_is_valid(nfd_path, cut92));
    CHECK((unsigned char)nfd_path[cut92 - 1] != 0xCCu);

    /* 3-byte and 4-byte truncation boundaries */
    const char *mb = "ab\xE2\x80\x94\xF0\x9F\x9A\x80z";
    CHECK(mcode_utf8_truncate_len(mb, 3) == 2);
    CHECK(mcode_utf8_truncate_len(mb, 4) == 2);
    CHECK(mcode_utf8_truncate_len(mb, 5) == 5);
    CHECK(mcode_utf8_truncate_len(mb, 8) == 5);
    CHECK(mcode_utf8_truncate_len(mb, 9) == 9);

    mcode_str san;
    mcode_str_init(&san);
    const char *bad_mix = "ok \xCC bad \xF0\x9F end";
    CHECK(mcode_utf8_sanitize(&san, bad_mix, strlen(bad_mix)));
    CHECK(mcode_utf8_is_valid(mcode_str_cstr(&san), san.len));
    CHECK(strstr(mcode_str_cstr(&san), "\xEF\xBF\xBD") != NULL);
    CHECK(strstr(mcode_str_cstr(&san), "end") != NULL);
    mcode_str_free(&san);

    char small_buf[7];
    mcode_utf8_copy(small_buf, sizeof small_buf, "abcde\xC3\xB6z");
    CHECK(mcode_utf8_is_valid(small_buf, strlen(small_buf)));
    CHECK_STR(small_buf, "abcde");

    char fit_buf[8];
    mcode_utf8_copy(fit_buf, sizeof fit_buf, "abcde\xC3\xB6z");
    CHECK(mcode_utf8_is_valid(fit_buf, strlen(fit_buf)));
    CHECK_STR(fit_buf, "abcde\xC3\xB6");

    char san_buf[32];
    mcode_utf8_copy(san_buf, sizeof san_buf, "hi\xCCthere");
    CHECK(mcode_utf8_is_valid(san_buf, strlen(san_buf)));
    CHECK(strstr(san_buf, "\xEF\xBF\xBD") != NULL);

    /* 2. Store save & remote JSON serialization must never poison-pill on invalid UTF-8 or NaN/Inf */
    char dir[MCODE_PATH_MAX], db_path[MCODE_PATH_MAX];
    make_temp_dir(dir, sizeof dir, "utf8-poison");
    snprintf(db_path, sizeof db_path, "%s/mcode.db", dir);

    char bad_tid[MCODE_ID_MAX] = "";
    char good_tid[MCODE_ID_MAX] = "";
    char after_tid[MCODE_ID_MAX] = "";
    {
        mcode_store s;
        mcode_store_init(&s);
        mcode_project *p = mcode_store_add_project(&s, dir, "PoisonProj");
        CHECK(p != NULL);
        if (p) {
            p->action_count = 1;
            memcpy(p->actions[0].name, "Act\xCC", 5);
            snprintf(p->actions[0].command, sizeof p->actions[0].command, "echo \x80 ok");

            mcode_thread *t_bad = mcode_store_add_thread(&s, p, "BadThread",
                                                         APP_AGENT_AGY, "", false, dir, "main");
            mcode_thread *t_good = mcode_store_add_thread(&s, p, "GoodThread",
                                                          APP_AGENT_CLAUDE, "", false, dir, "main");
            CHECK(t_bad != NULL && t_good != NULL);
            if (t_bad && t_good) {
                snprintf(bad_tid, sizeof bad_tid, "%s", t_bad->id);
                snprintf(good_tid, sizeof good_tid, "%s", t_good->id);
                t_bad->has_scroll_y = true;
                t_bad->scroll_y = (float)NAN;

                mcode_turn *tr = mcode_thread_add_turn(t_bad, "Analyze \xCC file");
                CHECK(tr != NULL);
                if (tr) {
                    tr->duration_sec = (float)NAN;
                    tr->cost_usd = (double)INFINITY;
                    tr->plan_steps = (mcode_plan_step *)calloc(1, sizeof *tr->plan_steps);
                    if (tr->plan_steps) {
                        tr->plan_step_count = 1;
                        memcpy(tr->plan_steps[0].title, "Step \xCC 1", 9);
                    }
                    mcode_block *tb = mcode_turn_add_block(tr, MCODE_BLOCK_TOOL);
                    CHECK(tb != NULL);
                    if (tb) {
                        snprintf(tb->tool_name, sizeof tb->tool_name, "Read");
                        static const char bad_detail[] = "...ic\xCC\xA7in o\xCC...";
                        memcpy(tb->tool_detail, bad_detail, sizeof bad_detail);
                        mcode_str_set(&tb->input, "in\xFFput");
                        mcode_str_set(&tb->output, "out\xFEput");
                        tb->duration_sec = -(float)INFINITY;
                    }
                    mcode_block *rb = mcode_turn_add_block(tr, MCODE_BLOCK_TEXT);
                    if (rb) mcode_str_set(&rb->text, "Reply with \x80 byte");
                }
                (void)mcode_thread_queue_push_ex(t_bad, "Queued \xCC follow-up", NULL, 0);

                mcode_turn *gtr = mcode_thread_add_turn(t_good, "Healthy prompt");
                if (gtr) {
                    mcode_block *gb = mcode_turn_add_block(gtr, MCODE_BLOCK_TEXT);
                    if (gb) mcode_str_set(&gb->text, "Healthy reply");
                }

                /* Remote JSON serializer must also succeed with strict yyjson_mut_write + yyjson_read */
                yyjson_mut_doc *rdoc = yyjson_mut_doc_new(NULL);
                yyjson_mut_val *rroot = mcode_remote_json_thread_full(rdoc, t_bad);
                yyjson_mut_doc_set_root(rdoc, rroot);
                size_t rlen = 0;
                char *rwire = yyjson_mut_write(rdoc, 0, &rlen);
                yyjson_mut_doc_free(rdoc);
                CHECK(rwire != NULL && rlen > 0);
                if (rwire) {
                    yyjson_doc *parsed = yyjson_read(rwire, rlen, 0);
                    CHECK(parsed != NULL);
                    yyjson_doc_free(parsed);
                    free(rwire);
                }

                /* Save must succeed and clear turns_dirty (no 33-hour rollback loop!) */
                CHECK(mcode_store_save(&s, db_path));
                CHECK(!t_bad->turns_dirty);
                CHECK(!t_good->turns_dirty);

                /* Subsequent threads added in the same session must also persist */
                mcode_thread *t_after = mcode_store_add_thread(&s, p, "AfterThread",
                                                               APP_AGENT_CODEX, "", false, dir, "main");
                CHECK(t_after != NULL);
                if (t_after) {
                    snprintf(after_tid, sizeof after_tid, "%s", t_after->id);
                    mcode_turn *atr = mcode_thread_add_turn(t_after, "Next prompt");
                    if (atr) {
                        mcode_block *ab = mcode_turn_add_block(atr, MCODE_BLOCK_TEXT);
                        if (ab) mcode_str_set(&ab->text, "Next reply");
                    }
                    CHECK(mcode_store_save(&s, db_path));
                }
            }
        }
        mcode_store_free(&s);
    }

    {
        mcode_store reloaded;
        mcode_store_init(&reloaded);
        CHECK(mcode_store_load(&reloaded, db_path));
        mcode_thread *rb = mcode_store_find_or_load_thread(&reloaded, bad_tid);
        mcode_thread *rg = mcode_store_find_or_load_thread(&reloaded, good_tid);
        mcode_thread *ra = mcode_store_find_or_load_thread(&reloaded, after_tid);
        CHECK(rb != NULL && rg != NULL && ra != NULL);
        if (rb) {
            CHECK(mcode_store_ensure_turns_loaded(&reloaded, rb));
            CHECK(rb->turn_count == 1 && rb->turns[0].block_count == 2);
            CHECK(isfinite(rb->turns[0].duration_sec) && rb->turns[0].duration_sec == 0.0f);
            CHECK(isfinite(rb->turns[0].cost_usd) && rb->turns[0].cost_usd == 0.0);
            CHECK(mcode_utf8_is_valid(rb->turns[0].blocks[0].tool_detail,
                                      strlen(rb->turns[0].blocks[0].tool_detail)));
            CHECK(strstr(rb->turns[0].blocks[0].tool_detail, "\xEF\xBF\xBD") != NULL);
            CHECK(strstr(mcode_str_cstr(&rb->turns[0].blocks[1].text), "Reply with ") != NULL);
        }
        if (rg) {
            CHECK(mcode_store_ensure_turns_loaded(&reloaded, rg));
            CHECK(rg->turn_count == 1 && rg->turns[0].block_count == 1);
            CHECK_STR(mcode_str_cstr(&rg->turns[0].blocks[0].text), "Healthy reply");
        }
        if (ra) {
            CHECK(mcode_store_ensure_turns_loaded(&reloaded, ra));
            CHECK(ra->turn_count == 1 && ra->turns[0].block_count == 1);
            CHECK_STR(mcode_str_cstr(&ra->turns[0].blocks[0].text), "Next reply");
        }
        mcode_store_free(&reloaded);
    }

#ifndef _WIN32
    /* 3. End-to-end mock Antigravity ACP with long Turkish NFD path + >256KB multibyte tool output */
    {
        char mock_agy[MCODE_PATH_MAX], agy_db[MCODE_PATH_MAX];
        snprintf(mock_agy, sizeof mock_agy, "%s/mock-agy-nfd.sh", dir);
        snprintf(agy_db, sizeof agy_db, "%s/agy-nfd.db", dir);
        FILE *f = fopen(mock_agy, "wb");
        CHECK(f != NULL);
        if (f) {
            fprintf(f,
                "#!/bin/sh\n"
                "while IFS= read -r line; do\n"
                "  case \"$line\" in\n"
                "    *'\"method\":\"initialize\"'*)\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"protocolVersion\":1}}\\n'\n"
                "      ;;\n"
                "    *'\"method\":\"session/new\"'*)\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":2,\"result\":{\"sessionId\":\"agy_nfd_1\"}}\\n'\n"
                "      ;;\n"
                "    *'\"method\":\"session/prompt\"'*)\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"agy_nfd_1\",\"update\":{\"sessionUpdate\":\"tool_call\",\"toolCallId\":\"tc1\",\"title\":\"Read PDF\",\"kind\":\"read\",\"rawInput\":{\"command\":\"cat %s\"}}}}\\n'\n"
                "      python3 -c 'import json; s=\"o\\u0308\"*100000; print(json.dumps({\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"agy_nfd_1\",\"update\":{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"tc1\",\"status\":\"completed\",\"rawOutput\":{\"output\":s}}}}))' 2>/dev/null || true\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"agy_nfd_1\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\",\"text\":\"PDF analyzed cleanly\"}}}}\\n'\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":{\"stopReason\":\"end_turn\"}}\\n'\n"
                "      exit 0\n"
                "      ;;\n"
                "  esac\n"
                "done\n",
                nfd_path);
            fclose(f);
            (void)chmod(mock_agy, 0755);
        }

        app_settings st;
        memset(&st, 0, sizeof st);
        snprintf(st.mcode.agy_bin, sizeof st.mcode.agy_bin, "%s", mock_agy);

        mcode_store s;
        mcode_store_init(&s);
        mcode_project *p = mcode_store_add_project(&s, dir, "AgyProj");
        mcode_thread *t = p ? mcode_store_add_thread(&s, p, "PDF Thread",
                                                     APP_AGENT_AGY, "", false, dir, "") : NULL;
        CHECK(t != NULL);
        char tid[MCODE_ID_MAX] = "";
        if (t) {
            snprintf(tid, sizeof tid, "%s", t->id);
            char err[128] = "";
            mcode_agent_run *run = mcode_agent_start_ex(t, &st, NULL, NULL,
                                                        "Read the Turkish PDF", NULL, 0,
                                                        err, sizeof err);
            CHECK(run != NULL);
            if (run) poll_agent_run_to_completion(run, t);
            CHECK(t->turn_count == 1 && t->turns[0].block_count >= 2);
            for (int bi = 0; bi < t->turns[0].block_count; ++bi) {
                const mcode_block *b = &t->turns[0].blocks[bi];
                CHECK(mcode_utf8_is_valid(b->tool_detail, strlen(b->tool_detail)));
                CHECK(mcode_utf8_is_valid(mcode_str_cstr(&b->output), b->output.len));
                CHECK(mcode_utf8_is_valid(mcode_str_cstr(&b->text), b->text.len));
            }
            CHECK(mcode_store_save(&s, agy_db));
        }
        mcode_store_free(&s);

        mcode_store s2;
        mcode_store_init(&s2);
        CHECK(mcode_store_load(&s2, agy_db));
        mcode_thread *rt = mcode_store_find_or_load_thread(&s2, tid);
        CHECK(rt != NULL);
        if (rt) {
            CHECK(mcode_store_ensure_turns_loaded(&s2, rt));
            CHECK(rt->turn_count == 1);
            bool saw_reply = false;
            for (int bi = 0; bi < rt->turns[0].block_count; ++bi) {
                if (strstr(mcode_str_cstr(&rt->turns[0].blocks[bi].text), "PDF analyzed cleanly")) {
                    saw_reply = true;
                }
            }
            CHECK(saw_reply);
        }
        mcode_store_free(&s2);
    }
#endif
}

static void test_store_multi_instance_races_and_dup_positions(void) {
    char dir[MCODE_PATH_MAX], db_path[MCODE_PATH_MAX];
    make_temp_dir(dir, sizeof dir, "store-races");
    snprintf(db_path, sizeof db_path, "%s/mcode.db", dir);

    char proj_id[MCODE_ID_MAX] = "";
    char t1_id[MCODE_ID_MAX] = "";
    char t2_id[MCODE_ID_MAX] = "";

    /* Seed DB with 1 project and 2 threads (1 turn each) */
    {
        mcode_store seed;
        mcode_store_init(&seed);
        mcode_project *p = mcode_store_add_project(&seed, dir, "RaceProj");
        CHECK(p != NULL);
        if (p) {
            snprintf(proj_id, sizeof proj_id, "%s", p->id);
            mcode_thread *t1 = mcode_store_add_thread(&seed, p, "Thread One",
                                                      APP_AGENT_CLAUDE, "", false, dir, "main");
            mcode_thread *t2 = mcode_store_add_thread(&seed, p, "Thread Two",
                                                      APP_AGENT_CODEX, "", false, dir, "main");
            CHECK(t1 != NULL && t2 != NULL);
            if (t1 && t2) {
                snprintf(t1_id, sizeof t1_id, "%s", t1->id);
                snprintf(t2_id, sizeof t2_id, "%s", t2->id);
                mcode_turn *tr1 = mcode_thread_add_turn(t1, "p1");
                if (tr1) {
                    mcode_block *b = mcode_turn_add_block(tr1, MCODE_BLOCK_TEXT);
                    if (b) mcode_str_set(&b->text, "r1");
                }
                mcode_turn *tr2 = mcode_thread_add_turn(t2, "p2");
                if (tr2) {
                    mcode_block *b = mcode_turn_add_block(tr2, MCODE_BLOCK_TEXT);
                    if (b) mcode_str_set(&b->text, "r2");
                }
                snprintf(seed.selected_thread_id, sizeof seed.selected_thread_id, "%s", t2->id);
                CHECK(mcode_store_save(&seed, db_path));
            }
        }
        mcode_store_free(&seed);
    }

    /* 1. Untouched thread in Instance A must NOT clobber turns/turn_count saved by Instance B */
    {
        mcode_store inst_a, inst_b;
        mcode_store_init(&inst_a);
        mcode_store_init(&inst_b);
        CHECK(mcode_store_load(&inst_a, db_path));
        CHECK(mcode_store_load(&inst_b, db_path));

        mcode_thread *b_t1 = mcode_store_find_thread(&inst_b, t1_id);
        CHECK(b_t1 != NULL);
        if (b_t1) {
            CHECK(mcode_store_ensure_turns_loaded(&inst_b, b_t1));
            mcode_turn *tr2 = mcode_thread_add_turn(b_t1, "p1-second");
            if (tr2) {
                mcode_block *b = mcode_turn_add_block(tr2, MCODE_BLOCK_TEXT);
                if (b) mcode_str_set(&b->text, "r1-second");
            }
            mcode_turn *tr3 = mcode_thread_add_turn(b_t1, "p1-third");
            if (tr3) {
                mcode_block *b = mcode_turn_add_block(tr3, MCODE_BLOCK_TEXT);
                if (b) mcode_str_set(&b->text, "r1-third");
            }
            CHECK(mcode_store_save(&inst_b, db_path));
        }

        /* Instance A edits T2 title (leaving T1 untouched with stale stored_turn_count==1) and saves */
        mcode_thread *a_t2 = mcode_store_find_thread(&inst_a, t2_id);
        CHECK(a_t2 != NULL);
        if (a_t2) {
            snprintf(a_t2->title, sizeof a_t2->title, "Thread Two Renamed");
        }
        /* Even a header-only edit on T1 while turns are unloaded must preserve DB's turn_count==3 */
        mcode_thread *a_t1 = mcode_store_find_thread(&inst_a, t1_id);
        CHECK(a_t1 != NULL && !a_t1->turns_loaded);
        if (a_t1) {
            snprintf(a_t1->title, sizeof a_t1->title, "Thread One Header Edit");
        }
        CHECK(mcode_store_save(&inst_a, db_path));
        mcode_store_free(&inst_a);
        mcode_store_free(&inst_b);

        mcode_store verify;
        mcode_store_init(&verify);
        CHECK(mcode_store_load(&verify, db_path));
        mcode_thread *v_t1 = mcode_store_find_thread(&verify, t1_id);
        mcode_thread *v_t2 = mcode_store_find_thread(&verify, t2_id);
        CHECK(v_t1 != NULL && v_t2 != NULL);
        if (v_t1) {
            CHECK_STR(v_t1->title, "Thread One Header Edit");
            CHECK(v_t1->stored_turn_count == 3);
            CHECK(mcode_store_ensure_turns_loaded(&verify, v_t1));
            CHECK(v_t1->turn_count == 3);
            CHECK_STR(mcode_str_cstr(&v_t1->turns[2].blocks[0].text), "r1-third");
        }
        if (v_t2) {
            CHECK_STR(v_t2->title, "Thread Two Renamed");
            CHECK(mcode_store_ensure_turns_loaded(&verify, v_t2));
            CHECK(v_t2->turn_count == 1);
        }
        mcode_store_free(&verify);
    }

    /* 2. Thread deleted by Instance B must NOT be resurrected as a 0-turn ghost by Instance A */
    {
        mcode_store inst_a, inst_b;
        mcode_store_init(&inst_a);
        mcode_store_init(&inst_b);
        CHECK(mcode_store_load(&inst_a, db_path));
        CHECK(mcode_store_load(&inst_b, db_path));

        CHECK(mcode_store_remove_thread(&inst_b, t1_id));
        CHECK(mcode_store_save(&inst_b, db_path));

        /* Instance A still has t1 unloaded; even if header changed, it has no dirty turns to write */
        mcode_thread *a_t1 = mcode_store_find_thread(&inst_a, t1_id);
        CHECK(a_t1 != NULL && !a_t1->turns_loaded);
        if (a_t1) snprintf(a_t1->title, sizeof a_t1->title, "Stale Ghost Title");
        CHECK(mcode_store_save(&inst_a, db_path));
        mcode_store_free(&inst_a);
        mcode_store_free(&inst_b);

        mcode_store verify;
        mcode_store_init(&verify);
        CHECK(mcode_store_load(&verify, db_path));
        CHECK(mcode_store_find_or_load_thread(&verify, t1_id) == NULL);
        CHECK(mcode_store_find_or_load_thread(&verify, t2_id) != NULL);
        mcode_store_free(&verify);
    }

    /* 3. Concurrent new threads get distinct DB positions instead of colliding */
    {
        mcode_store inst_a, inst_b;
        mcode_store_init(&inst_a);
        mcode_store_init(&inst_b);
        CHECK(mcode_store_load(&inst_a, db_path));
        CHECK(mcode_store_load(&inst_b, db_path));

        mcode_project *pa = mcode_store_find_project(&inst_a, proj_id);
        mcode_project *pb = mcode_store_find_project(&inst_b, proj_id);
        CHECK(pa != NULL && pb != NULL);
        char ta_id[MCODE_ID_MAX] = "", tb_id[MCODE_ID_MAX] = "";
        if (pa && pb) {
            mcode_thread *ta = mcode_store_add_thread(&inst_a, pa, "Conc A",
                                                      APP_AGENT_CLAUDE, "", false, dir, "main");
            mcode_thread *tb = mcode_store_add_thread(&inst_b, pb, "Conc B",
                                                      APP_AGENT_CODEX, "", false, dir, "main");
            CHECK(ta != NULL && tb != NULL);
            if (ta && tb) {
                CHECK(ta->position == tb->position); /* Both initially picked the same position */
                snprintf(ta_id, sizeof ta_id, "%s", ta->id);
                snprintf(tb_id, sizeof tb_id, "%s", tb->id);
                (void)mcode_thread_add_turn(ta, "from A");
                (void)mcode_thread_add_turn(tb, "from B");
                CHECK(mcode_store_save(&inst_a, db_path));
                CHECK(mcode_store_save(&inst_b, db_path));
            }
        }
        mcode_store_free(&inst_a);
        mcode_store_free(&inst_b);

        mcode_store verify;
        mcode_store_init(&verify);
        CHECK(mcode_store_load(&verify, db_path));
        mcode_thread *va = mcode_store_find_thread(&verify, ta_id);
        mcode_thread *vb = mcode_store_find_thread(&verify, tb_id);
        CHECK(va != NULL && vb != NULL);
        if (va && vb) {
            CHECK(va->position != vb->position);
            CHECK(vb->position > va->position);
        }
        mcode_store_free(&verify);
    }

    /* 4. Duplicate positions at pagination boundaries must never skip threads */
    {
        char dup_db[MCODE_PATH_MAX];
        snprintf(dup_db, sizeof dup_db, "%s/dup-pos.db", dir);
        const int n_open = MCODE_THREADS_PAGE_SIZE + 7;
        const int n_settled = MCODE_THREADS_PAGE_SIZE + 5;
        char dproj_id[MCODE_ID_MAX] = "";
        {
            mcode_store s;
            mcode_store_init(&s);
            mcode_project *p = mcode_store_add_project(&s, dir, "DupPosProj");
            CHECK(p != NULL);
            if (p) {
                snprintf(dproj_id, sizeof dproj_id, "%s", p->id);
                for (int i = 0; i < n_open; ++i) {
                    char title[48];
                    snprintf(title, sizeof title, "Open %03d", i);
                    mcode_thread *t = mcode_store_add_thread(&s, p, title, APP_AGENT_CLAUDE,
                                                             "", false, dir, "");
                    if (t) (void)mcode_thread_add_turn(t, "open turn");
                }
                for (int i = 0; i < n_settled; ++i) {
                    char title[48];
                    snprintf(title, sizeof title, "Settled %03d", i);
                    mcode_thread *t = mcode_store_add_thread(&s, p, title, APP_AGENT_CODEX,
                                                             "", false, dir, "");
                    if (t) {
                        t->state = MCODE_THREAD_SETTLED;
                        (void)mcode_thread_add_turn(t, "settled turn");
                    }
                }
                /* Clear selected_thread_id so load() doesn't eagerly pull a random-ID
                 * page-2 settled thread into page 1 once all positions tie at 100. */
                s.selected_thread_id[0] = '\0';
                CHECK(mcode_store_save(&s, dup_db));
            }
            mcode_store_free(&s);
        }

        /* Force every thread row to share position = 100 to simulate historical duplicate positions */
        sqlite3 *raw_db = NULL;
        CHECK(sqlite3_open(dup_db, &raw_db) == SQLITE_OK);
        if (raw_db) {
            CHECK(sqlite3_exec(raw_db, "UPDATE threads SET position = 100;", NULL, NULL, NULL) == SQLITE_OK);
            sqlite3_close(raw_db);
        }

        mcode_store s;
        mcode_store_init(&s);
        CHECK(mcode_store_load(&s, dup_db));
        CHECK(mcode_store_project_unloaded_open_count(&s, dproj_id) == 7);
        CHECK(mcode_store_unloaded_settled_count(&s) == 5);
        int more_open = mcode_store_load_more_project_threads(&s, dproj_id, MCODE_THREADS_PAGE_SIZE);
        int more_settled = mcode_store_load_more_settled_threads(&s, MCODE_THREADS_PAGE_SIZE);
        CHECK(more_open == 7);
        CHECK(more_settled == 5);
        CHECK(mcode_store_project_unloaded_open_count(&s, dproj_id) == 0);
        CHECK(mcode_store_unloaded_settled_count(&s) == 0);
        CHECK(s.thread_count == n_open + n_settled);
        mcode_store_free(&s);
    }
}

static void test_fast_commit_msg_and_warm_pool(void) {
    /* 1. Fast model selection for automatic one-shot generation */
    {
        mcode_model_catalog cat;
        mcode_model_catalog_init(&cat);
        char fm[APP_MODEL_NAME_MAX] = "", fe[APP_EFFORT_NAME_MAX] = "";

        /* Unloaded AGY/Claude catalogs must not guess fast models */
        CHECK(!mcode_agent_resolve_one_shot_fast_model(&cat, APP_AGENT_AGY, "gemini-4-neon-xhigh",
                                                       fm, sizeof fm, fe, sizeof fe));
        CHECK(!mcode_agent_resolve_one_shot_fast_model(&cat, APP_AGENT_CLAUDE, "opus",
                                                       fm, sizeof fm, fe, sizeof fe));

        /* Loaded AGY catalog matches future/renamed fast families dynamically, ignoring high tiers */
        cat.loaded_agy = true;
        cat.count[APP_AGENT_AGY] = 0;
        snprintf(cat.items[APP_AGENT_AGY][0].id, sizeof cat.items[APP_AGENT_AGY][0].id,
                 "gemini-5-neon-high");
        snprintf(cat.items[APP_AGENT_AGY][1].id, sizeof cat.items[APP_AGENT_AGY][1].id,
                 "gemini-5-helium-high");
        snprintf(cat.items[APP_AGENT_AGY][2].id, sizeof cat.items[APP_AGENT_AGY][2].id,
                 "gemini-5-helium-low");
        cat.count[APP_AGENT_AGY] = 3;
        CHECK(mcode_agent_resolve_one_shot_fast_model(&cat, APP_AGENT_AGY, "gemini-5-neon-xhigh",
                                                      fm, sizeof fm, fe, sizeof fe));
        CHECK_STR(fm, "gemini-5-helium-low");
        CHECK_STR(fe, "");
        /* Already on a fast tier: keep user's model for low-effort resolution */
        CHECK(!mcode_agent_resolve_one_shot_fast_model(&cat, APP_AGENT_AGY, "gemini-5-flash-high",
                                                       fm, sizeof fm, fe, sizeof fe));
        /* If all fast models are removed from the live catalog, returns false cleanly */
        cat.count[APP_AGENT_AGY] = 1;
        CHECK(!mcode_agent_resolve_one_shot_fast_model(&cat, APP_AGENT_AGY, "gemini-5-neon-xhigh",
                                                       fm, sizeof fm, fe, sizeof fe));

        /* Loaded Claude catalog picks haiku at low effort instead of opus */
        cat.loaded_claude = true;
        CHECK(mcode_agent_resolve_one_shot_fast_model(&cat, APP_AGENT_CLAUDE, "opus",
                                                      fm, sizeof fm, fe, sizeof fe));
        CHECK_STR(fm, "haiku");
        CHECK_STR(fe, "low");
        CHECK(!mcode_agent_resolve_one_shot_fast_model(&cat, APP_AGENT_CLAUDE, "haiku",
                                                       fm, sizeof fm, fe, sizeof fe));

        /* Live Codex catalog matches version-agnostic mini/spark; unloaded catalog returns false */
        cat.loaded_codex = false;
        cat.count[APP_AGENT_CODEX] = 1;
        memset(&cat.items[APP_AGENT_CODEX][0], 0, sizeof cat.items[APP_AGENT_CODEX][0]);
        snprintf(cat.items[APP_AGENT_CODEX][0].id, sizeof cat.items[APP_AGENT_CODEX][0].id,
                 "gpt-6-mini");
        snprintf(cat.items[APP_AGENT_CODEX][0].efforts[0], 24, "low");
        cat.items[APP_AGENT_CODEX][0].effort_count = 1;
        CHECK(!mcode_agent_resolve_one_shot_fast_model(&cat, APP_AGENT_CODEX, "gpt-6.3-astra",
                                                       fm, sizeof fm, fe, sizeof fe));
        cat.loaded_codex = true;
        CHECK(mcode_agent_resolve_one_shot_fast_model(&cat, APP_AGENT_CODEX, "gpt-6.3-astra",
                                                      fm, sizeof fm, fe, sizeof fe));
        CHECK_STR(fm, "gpt-6-mini");
        CHECK_STR(fe, "low");

        mcode_model_catalog_free(&cat);
    }

    /* 2. Combined stat+patch and untracked-skip git commit context collection */
    {
        char repo[MCODE_PATH_MAX], err[256] = "";
        make_temp_dir(repo, sizeof repo, "cctx");
        if (mcode_git_init_repo(repo, err, sizeof err)) {
            int rc = 0;
            const char *c1[] = { "git", "config", "user.name", "Mcode Test", NULL };
            const char *c2[] = { "git", "config", "user.email", "test@mcode.local", NULL };
            (void)mcode_proc_run_capture(c1, repo, true, &rc, NULL, NULL);
            (void)mcode_proc_run_capture(c2, repo, true, &rc, NULL, NULL);

            CHECK(mcode_file_write(repo, "app.c", "int v = 1;\n", 11, err, sizeof err));
            CHECK(mcode_git_commit_all(repo, "feat: initial app", err, sizeof err));

            /* Tracked-only change (no untracked files) */
            CHECK(mcode_file_write(repo, "app.c", "int v = 2;\n", 11, err, sizeof err));
            char *ctx = NULL;
            CHECK(mcode_git_collect_commit_context(repo, false, 8192, &ctx) && ctx != NULL);
            if (ctx) {
                CHECK(strstr(ctx, "Recent commits:\n") != NULL);
                CHECK(strstr(ctx, "feat: initial app") != NULL);
                CHECK(strstr(ctx, "Changed files:\n") != NULL);
                CHECK(strstr(ctx, "Diff stat:\n") != NULL);
                CHECK(strstr(ctx, "Diff:\n") != NULL);
                CHECK(strstr(ctx, "+int v = 2;") != NULL);
                CHECK(strstr(ctx, "New file ") == NULL);
                free(ctx);
                ctx = NULL;
            }

            /* Stage app.c and add an untracked file; verify staged_only vs all */
            CHECK(mcode_git_stage_file(repo, "app.c", err, sizeof err));
            CHECK(mcode_file_write(repo, "extra.txt", "hello extra\n", 12, err, sizeof err));
            CHECK(mcode_git_collect_commit_context(repo, true, 8192, &ctx) && ctx != NULL);
            if (ctx) {
                CHECK(strstr(ctx, "Staged files:\n") != NULL);
                CHECK(strstr(ctx, "Diff stat:\n") != NULL);
                CHECK(strstr(ctx, "+int v = 2;") != NULL);
                CHECK(strstr(ctx, "extra.txt") == NULL);
                free(ctx);
                ctx = NULL;
            }
            CHECK(mcode_git_collect_commit_context(repo, false, 8192, &ctx) && ctx != NULL);
            if (ctx) {
                CHECK(strstr(ctx, "New file extra.txt:\n") != NULL);
                CHECK(strstr(ctx, "hello extra") != NULL);
                free(ctx);
            }
        }
    }

#ifndef _WIN32
    /* 3. Streaming early completion (returns before slow CLI exit teardown) */
    {
        char tmp_dir[MCODE_PATH_MAX];
        make_temp_dir(tmp_dir, sizeof tmp_dir, "fastos");

        char slow_exit_codex[MCODE_PATH_MAX], slow_exit_agy[MCODE_PATH_MAX];
        snprintf(slow_exit_codex, sizeof slow_exit_codex, "%s/slow-exit-codex.sh", tmp_dir);
        snprintf(slow_exit_agy, sizeof slow_exit_agy, "%s/slow-exit-agy.sh", tmp_dir);

        FILE *f = fopen(slow_exit_codex, "wb");
        CHECK(f != NULL);
        if (f) {
            fprintf(f,
                "#!/bin/sh\n"
                "cat >/dev/null\n"
                "printf '{\"type\":\"item.completed\",\"item\":{\"type\":\"agent_message\",\"text\":\"fix: return early on codex\"}}\\n'\n"
                "printf '{\"type\":\"turn.completed\"}\\n'\n"
                "sleep 5\n");
            fclose(f);
            (void)chmod(slow_exit_codex, 0755);
        }

        f = fopen(slow_exit_agy, "wb");
        CHECK(f != NULL);
        if (f) {
            fprintf(f,
                "#!/bin/sh\n"
                "printf '{\"event\":\"result\",\"result\":{\"status\":\"SUCCESS\",\"response\":\"fix: return early on agy\"}}\\n'\n"
                "sleep 5\n");
            fclose(f);
            (void)chmod(slow_exit_agy, 0755);
        }

        app_settings s;
        memset(&s, 0, sizeof s);
        snprintf(s.mcode.claude_bin, sizeof s.mcode.claude_bin, "/nonexistent/claude");
        snprintf(s.mcode.codex_bin, sizeof s.mcode.codex_bin, "%s", slow_exit_codex);
        snprintf(s.mcode.agy_bin, sizeof s.mcode.agy_bin, "%s", slow_exit_agy);

        mcode_model_catalog cat;
        mcode_model_catalog_init(&cat);

        double t0 = mcode_now_mono();
        mcode_commit_msg_run *c1 = mcode_agent_start_commit_msg(
            APP_AGENT_CODEX, "gpt-5.4", "low", true, NULL, tmp_dir, &s, &cat,
            "diff --git a/a.c b/a.c\n+int a = 1;\n");
        CHECK(c1 != NULL);
        if (c1) {
            char msg[256] = "";
            bool ok = false, done = false;
            for (int w = 0; w < 200 && !done; ++w) {
                usleep(10000);
                done = mcode_agent_poll_commit_msg(c1, msg, sizeof msg, &ok);
            }
            double dt = mcode_now_mono() - t0;
            CHECK(done && ok);
            CHECK_STR(msg, "fix: return early on codex");
            CHECK(dt < 2.5);
            mcode_agent_commit_msg_destroy(c1);
        }

        t0 = mcode_now_mono();
        mcode_commit_msg_run *c2 = mcode_agent_start_commit_msg(
            APP_AGENT_AGY, "gemini-helium-low", "", true, NULL, tmp_dir, &s, &cat,
            "diff --git a/a.c b/a.c\n+int b = 2;\n");
        CHECK(c2 != NULL);
        if (c2) {
            char msg[256] = "";
            bool ok = false, done = false;
            for (int w = 0; w < 200 && !done; ++w) {
                usleep(10000);
                done = mcode_agent_poll_commit_msg(c2, msg, sizeof msg, &ok);
            }
            double dt = mcode_now_mono() - t0;
            CHECK(done && ok);
            CHECK_STR(msg, "fix: return early on agy");
            CHECK(dt < 2.5);
            mcode_agent_commit_msg_destroy(c2);
        }

        /* 4. Warm persistent one-shot worker pool: reuse, model switch, permission deny, cold fallback */
        char warm_agy[MCODE_PATH_MAX], warm_codex[MCODE_PATH_MAX], old_agy[MCODE_PATH_MAX];
        char agy_spawns[MCODE_PATH_MAX], codex_spawns[MCODE_PATH_MAX], old_agy_log[MCODE_PATH_MAX];
        char agy_perm_log[MCODE_PATH_MAX], codex_log[MCODE_PATH_MAX];
        snprintf(warm_agy, sizeof warm_agy, "%s/warm-agy.sh", tmp_dir);
        snprintf(warm_codex, sizeof warm_codex, "%s/warm-codex.sh", tmp_dir);
        snprintf(old_agy, sizeof old_agy, "%s/old-agy.sh", tmp_dir);
        snprintf(agy_spawns, sizeof agy_spawns, "%s/agy.spawns", tmp_dir);
        snprintf(codex_spawns, sizeof codex_spawns, "%s/codex.spawns", tmp_dir);
        snprintf(old_agy_log, sizeof old_agy_log, "%s/old-agy.log", tmp_dir);
        snprintf(agy_perm_log, sizeof agy_perm_log, "%s/agy.perm", tmp_dir);
        snprintf(codex_log, sizeof codex_log, "%s/codex.rpc", tmp_dir);

        f = fopen(warm_agy, "wb");
        CHECK(f != NULL);
        if (f) {
            fprintf(f,
                "#!/bin/sh\n"
                "printf 'spawn\\n' >> '%s'\n"
                "sess=0\n"
                "model='default'\n"
                "while IFS= read -r line; do\n"
                "  case \"$line\" in\n"
                "    *'\"method\":\"initialize\"'*)\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"protocolVersion\":1}}\\n'\n"
                "      ;;\n"
                "    *'\"method\":\"session/new\"'*)\n"
                "      sess=$((sess + 1))\n"
                "      rid=$(printf '%%s' \"$line\" | sed -n 's/.*\"id\":\\([0-9][0-9]*\\).*/\\1/p')\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":%%s,\"result\":{\"sessionId\":\"s%%s\",\"models\":{\"currentModelId\":\"gemini-4-neon-high\"}}}\\n' \"$rid\" \"$sess\"\n"
                "      ;;\n"
                "    *'\"method\":\"session/set_model\"'*)\n"
                "      rid=$(printf '%%s' \"$line\" | sed -n 's/.*\"id\":\\([0-9][0-9]*\\).*/\\1/p')\n"
                "      model=$(printf '%%s' \"$line\" | sed -n 's/.*\"modelId\":\"\\([^\"]*\\)\".*/\\1/p')\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":%%s,\"result\":{}}\\n' \"$rid\"\n"
                "      ;;\n"
                "    *'\"method\":\"session/prompt\"'*)\n"
                "      rid=$(printf '%%s' \"$line\" | sed -n 's/.*\"id\":\\([0-9][0-9]*\\).*/\\1/p')\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":999,\"method\":\"session/request_permission\",\"params\":{\"toolCall\":{\"title\":\"bash\"}}}\\n'\n"
                "      IFS= read -r perm_reply\n"
                "      printf '%%s\\n' \"$perm_reply\" >> '%s'\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"s%%s\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\",\"text\":\"feat: warm agy %%s #%%s\"}}}}\\n' \"$sess\" \"$model\" \"$sess\"\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":%%s,\"result\":{\"stopReason\":\"end_turn\"}}\\n' \"$rid\"\n"
                "      ;;\n"
                "  esac\n"
                "done\n",
                agy_spawns, agy_perm_log);
            fclose(f);
            (void)chmod(warm_agy, 0755);
        }

        f = fopen(warm_codex, "wb");
        CHECK(f != NULL);
        if (f) {
            fprintf(f,
                "#!/bin/sh\n"
                "printf 'spawn\\n' >> '%s'\n"
                "th=0\n"
                "while IFS= read -r line; do\n"
                "  printf '%%s\\n' \"$line\" >> '%s'\n"
                "  case \"$line\" in\n"
                "    *'\"method\":\"initialize\"'*)\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{\"userAgent\":\"mock\"}}\\n'\n"
                "      ;;\n"
                "    *'\"method\":\"thread/start\"'*)\n"
                "      th=$((th + 1))\n"
                "      rid=$(printf '%%s' \"$line\" | sed -n 's/.*\"id\":\\([0-9][0-9]*\\).*/\\1/p')\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":%%s,\"result\":{\"thread\":{\"id\":\"t%%s\"}}}\\n' \"$rid\" \"$th\"\n"
                "      ;;\n"
                "    *'\"method\":\"turn/start\"'*)\n"
                "      rid=$(printf '%%s' \"$line\" | sed -n 's/.*\"id\":\\([0-9][0-9]*\\).*/\\1/p')\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"id\":%%s,\"result\":{}}\\n' \"$rid\"\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"item/agentMessage/delta\",\"params\":{\"threadId\":\"t%%s\",\"delta\":\"chore: warm codex #%%s\"}}\\n' \"$th\" \"$th\"\n"
                "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"turn/completed\",\"params\":{\"threadId\":\"t%%s\",\"turn\":{\"status\":\"completed\"}}}\\n' \"$th\"\n"
                "      ;;\n"
                "  esac\n"
                "done\n",
                codex_spawns, codex_log);
            fclose(f);
            (void)chmod(warm_codex, 0755);
        }

        f = fopen(old_agy, "wb");
        CHECK(f != NULL);
        if (f) {
            fprintf(f,
                "#!/bin/sh\n"
                "printf '%%s\\n' \"$1\" >> '%s'\n"
                "if [ \"$1\" = \"acp\" ]; then\n"
                "  echo 'unknown flag --include-default-customizations' >&2\n"
                "  exit 2\n"
                "fi\n"
                "printf '{\"event\":\"result\",\"result\":{\"status\":\"SUCCESS\",\"response\":\"fix: cold fallback works\"}}\\n'\n",
                old_agy_log);
            fclose(f);
            (void)chmod(old_agy, 0755);
        }

        mcode_one_shot_pool *pool = mcode_one_shot_pool_create();
        CHECK(pool != NULL);
        snprintf(s.mcode.agy_bin, sizeof s.mcode.agy_bin, "%s", warm_agy);
        snprintf(s.mcode.codex_bin, sizeof s.mcode.codex_bin, "%s", warm_codex);

        /* Two sequential AGY requests reuse 1 warm ACP process across different models */
        for (int req = 0; req < 2; ++req) {
            const char *m = (req == 0) ? "gemini-helium-low" : "gemini-4-neon-low";
            mcode_commit_msg_run *r = mcode_agent_start_commit_msg_ex(
                APP_AGENT_AGY, m, "", true, NULL, tmp_dir, &s, &cat, pool,
                "diff --git a/x.c b/x.c\n+int x = 1;\n");
            CHECK(r != NULL);
            if (r) {
                char msg[256] = "";
                bool ok = false, done = false;
                for (int w = 0; w < 300 && !done; ++w) {
                    usleep(10000);
                    done = mcode_agent_poll_commit_msg(r, msg, sizeof msg, &ok);
                }
                CHECK(done && ok);
                CHECK_STR(msg, req == 0 ? "feat: warm agy gemini-helium-low #1"
                                        : "feat: warm agy gemini-4-neon-low #2");
                mcode_agent_commit_msg_destroy(r);
            }
        }
        {
            int spawns = 0;
            FILE *sf = fopen(agy_spawns, "rb");
            CHECK(sf != NULL);
            if (sf) {
                int ch;
                while ((ch = fgetc(sf)) != EOF) if (ch == '\n') ++spawns;
                fclose(sf);
            }
            CHECK(spawns == 1);

            FILE *pf = fopen(agy_perm_log, "rb");
            CHECK(pf != NULL);
            if (pf) {
                char pbuf[1024] = "";
                size_t nr = fread(pbuf, 1, sizeof pbuf - 1, pf);
                pbuf[nr] = '\0';
                fclose(pf);
                CHECK(strstr(pbuf, "\"outcome\":\"cancelled\"") != NULL);
            }
        }

        /* Two sequential Codex requests reuse 1 warm app-server process with baseInstructions */
        for (int req = 0; req < 2; ++req) {
            mcode_commit_msg_run *r = mcode_agent_start_commit_msg_ex(
                APP_AGENT_CODEX, "gpt-5.4", "low", true, NULL, tmp_dir, &s, &cat, pool,
                "diff --git a/y.c b/y.c\n+int y = 2;\n");
            CHECK(r != NULL);
            if (r) {
                char msg[256] = "";
                bool ok = false, done = false;
                for (int w = 0; w < 300 && !done; ++w) {
                    usleep(10000);
                    done = mcode_agent_poll_commit_msg(r, msg, sizeof msg, &ok);
                }
                CHECK(done && ok);
                CHECK_STR(msg, req == 0 ? "chore: warm codex #1" : "chore: warm codex #2");
                mcode_agent_commit_msg_destroy(r);
            }
        }
        {
            int spawns = 0;
            FILE *sf = fopen(codex_spawns, "rb");
            CHECK(sf != NULL);
            if (sf) {
                int ch;
                while ((ch = fgetc(sf)) != EOF) if (ch == '\n') ++spawns;
                fclose(sf);
            }
            CHECK(spawns == 1);

            FILE *cf = fopen(codex_log, "rb");
            CHECK(cf != NULL);
            if (cf) {
                char cbuf[4096] = "";
                size_t nr = fread(cbuf, 1, sizeof cbuf - 1, cf);
                cbuf[nr] = '\0';
                fclose(cf);
                CHECK(strstr(cbuf, "\"ephemeral\":true") != NULL);
                CHECK(strstr(cbuf, "\"baseInstructions\":") != NULL);
            }
        }

        /* Older CLI failing ACP handshake transparently falls back to cold -p and caches disable */
        snprintf(s.mcode.agy_bin, sizeof s.mcode.agy_bin, "%s", old_agy);
        for (int req = 0; req < 2; ++req) {
            mcode_commit_msg_run *r = mcode_agent_start_commit_msg_ex(
                APP_AGENT_AGY, "gemini-helium-low", "", true, NULL, tmp_dir, &s, &cat, pool,
                "diff --git a/z.c b/z.c\n+int z = 3;\n");
            CHECK(r != NULL);
            if (r) {
                char msg[256] = "";
                bool ok = false, done = false;
                for (int w = 0; w < 300 && !done; ++w) {
                    usleep(10000);
                    done = mcode_agent_poll_commit_msg(r, msg, sizeof msg, &ok);
                }
                CHECK(done && ok);
                CHECK_STR(msg, "fix: cold fallback works");
                mcode_agent_commit_msg_destroy(r);
            }
        }
        {
            FILE *lf = fopen(old_agy_log, "rb");
            CHECK(lf != NULL);
            if (lf) {
                char lbuf[256] = "";
                size_t nr = fread(lbuf, 1, sizeof lbuf - 1, lf);
                lbuf[nr] = '\0';
                fclose(lf);
                /* 1st request: acp (failed) -> -p (succeeded). 2nd request: straight to -p. */
                CHECK_STR(lbuf, "acp\n-p\n-p\n");
            }
        }

        mcode_one_shot_pool_begin_shutdown(pool);
        mcode_one_shot_pool_destroy(pool);
        mcode_model_catalog_free(&cat);
    }
#endif
}

static void test_pr_desc_context_and_parser(void) {
    /* 1. Sanitizer & provider parser */
    char title[160] = "";
    char body[1024] = "";
    const char *structured =
        "```markdown\n"
        "TITLE: Add AI PR description generator.\n"
        "BODY:\n"
        "## Summary\n"
        "- Collect branch commits and diff against base\n"
        "- Populate PR modal via warm one-shot pool\n"
        "```";
    CHECK(mcode_agent_sanitize_pr_desc(structured, title, sizeof title, body, sizeof body));
    CHECK_STR(title, "Add AI PR description generator");
    CHECK(strstr(body, "## Summary") != NULL);
    CHECK(strstr(body, "warm one-shot pool") != NULL);
    CHECK(strstr(body, "```") == NULL);

    /* Fallback without TITLE:/BODY: prefixes */
    title[0] = '\0'; body[0] = '\0';
    CHECK(mcode_agent_sanitize_pr_desc("feat: wire logcat crash helper\n\n- Adds crash extractor\n",
                                       title, sizeof title, body, sizeof body));
    CHECK_STR(title, "feat: wire logcat crash helper");
    CHECK(strstr(body, "Adds crash extractor") != NULL);

    /* Reject empty */
    CHECK(!mcode_agent_sanitize_pr_desc("   \n\t ", title, sizeof title, body, sizeof body));

    /* Claude stream-json response parsing */
    const char *cl_json =
        "{\"type\":\"result\",\"result\":\"TITLE: Fix retry backoff\\nBODY:\\n- Clamp max retry delay\"}\n";
    title[0] = '\0'; body[0] = '\0';
    CHECK(mcode_agent_parse_pr_desc_response(APP_AGENT_CLAUDE, cl_json, strlen(cl_json),
                                             title, sizeof title, body, sizeof body));
    CHECK_STR(title, "Fix retry backoff");
    CHECK(strstr(body, "Clamp max retry delay") != NULL);

    /* 2. Real git repo branch + uncommitted PR context collection */
    char repo[MCODE_PATH_MAX];
    make_temp_dir(repo, sizeof repo, "prctx");
    char err[256] = "";
    CHECK(mcode_git_init_repo(repo, err, sizeof err));

    int rc = -1;
    char *out = NULL;
    const char *cfg_n[] = { "git", "config", "user.name", "Tester", NULL };
    const char *cfg_e[] = { "git", "config", "user.email", "test@example.com", NULL };
    CHECK(mcode_proc_run_capture(cfg_n, repo, true, &rc, &out, NULL) && rc == 0);
    free(out); out = NULL;
    CHECK(mcode_proc_run_capture(cfg_e, repo, true, &rc, &out, NULL) && rc == 0);
    free(out); out = NULL;

    CHECK(mcode_file_write(repo, "app.c", "int main(void) { return 0; }\n", 29, err, sizeof err));
    CHECK(mcode_git_commit_all(repo, "chore: initial commit", err, sizeof err));

    /* Rename initial branch to main if git defaulted to master */
    const char *br_main[] = { "git", "branch", "-M", "main", NULL };
    CHECK(mcode_proc_run_capture(br_main, repo, true, &rc, &out, NULL) && rc == 0);
    free(out); out = NULL;

    CHECK(mcode_git_create_branch(repo, "feat/pr-summary", NULL, err, sizeof err));
    CHECK(mcode_file_write(repo, "app.c", "int helper(void) { return 42; }\nint main(void) { return helper(); }\n",
                           68, err, sizeof err));
    CHECK(mcode_git_commit_all(repo, "feat: add helper function", err, sizeof err));
    CHECK(mcode_file_write(repo, "README.md", "# PR Summary Test\n", 18, err, sizeof err));

    char *ctx = NULL;
    CHECK(mcode_git_collect_pr_context(repo, 8192, &ctx) && ctx != NULL);
    if (ctx) {
        CHECK(strstr(ctx, "feat/pr-summary") != NULL);
        CHECK(strstr(ctx, "main") != NULL);
        CHECK(strstr(ctx, "feat: add helper function") != NULL);
        CHECK(strstr(ctx, "helper") != NULL);
        CHECK(strstr(ctx, "README.md") != NULL);
        free(ctx);
    }

#ifndef _WIN32
    /* 3. End-to-end async mcode_agent_start_pr_desc_ex with mock claude CLI */
    {
        char mock_cl[MCODE_PATH_MAX];
        snprintf(mock_cl, sizeof mock_cl, "%s/mock-claude-pr.sh", repo);
        FILE *f = fopen(mock_cl, "wb");
        CHECK(f != NULL);
        if (f) {
            fprintf(f,
                    "#!/bin/sh\n"
                    "printf '{\"type\":\"result\",\"result\":\"TITLE: Add PR summary helper\\\\nBODY:\\\\n## Summary\\\\n- Adds branch diff context\\\\n\"}\\n'\n");
            fclose(f);
            chmod(mock_cl, 0755);

            app_settings *st = (app_settings *)calloc(1, sizeof *st);
            CHECK(st != NULL);
            if (st) {
                snprintf(st->mcode.claude_bin, sizeof st->mcode.claude_bin, "%s", mock_cl);
                mcode_pr_desc_run *run = mcode_agent_start_pr_desc_ex(
                    APP_AGENT_CLAUDE, "", "low", false, NULL, repo, st, NULL, NULL,
                    "Branch: feat/pr-summary (base: main)\n+int helper(void);\n");
                CHECK(run != NULL);
                if (run) {
                    char gt[160] = "", gb[1024] = "";
                    bool ok = false, done = false;
                    for (int i = 0; i < 400 && !done; ++i) {
                        usleep(10000);
                        done = mcode_agent_poll_pr_desc(run, gt, sizeof gt, gb, sizeof gb, &ok);
                    }
                    CHECK(done && ok);
                    CHECK_STR(gt, "Add PR summary helper");
                    CHECK(strstr(gb, "Adds branch diff context") != NULL);
                    mcode_agent_pr_desc_destroy(run);
                }
                free(st);
            }
        }
    }
#endif
}

static void test_android_logcat_crash_extraction(void) {
    static const char *const k_lines[] = {
        "12-25 10:00:01.000 I/ActivityManager( 100): Start proc com.demo",
        "12-25 10:00:02.000 E/OldTag( 100): Transient socket reset",
        "12-25 10:00:03.000 I/OkHttp( 100): GET /api/v1 200",
        "12-25 10:00:05.100 E/AndroidRuntime( 200): FATAL EXCEPTION: main",
        "12-25 10:00:05.101 E/AndroidRuntime( 200): java.lang.NullPointerException: missing token",
        "12-25 10:00:05.102 E/AndroidRuntime( 200): \tat com.demo.AuthRepo.refresh(AuthRepo.kt:42)",
        "12-25 10:00:05.103 E/AndroidRuntime( 200): Caused by: java.lang.IllegalStateException: closed",
        "12-25 10:00:06.000 I/SurfaceFlinger(  50): Vsync tick",
    };
    mcode_android_log_entry entries[8];
    int n = 0;
    for (size_t i = 0; i < sizeof k_lines / sizeof k_lines[0]; ++i) {
        CHECK(mcode_android_parse_logcat_line(k_lines[i], &entries[n]));
        entries[n].seq = (uint64_t)(n + 1);
        ++n;
    }

    char crash[4096] = "";
    CHECK(mcode_android_extract_last_crash(entries, n, crash, sizeof crash));
    CHECK(strstr(crash, "FATAL EXCEPTION: main") != NULL);
    CHECK(strstr(crash, "AuthRepo.kt:42") != NULL);
    CHECK(strstr(crash, "Caused by: java.lang.IllegalStateException") != NULL);
    CHECK(strstr(crash, "Transient socket reset") == NULL);
    CHECK(strstr(crash, "SurfaceFlinger") == NULL);

    /* Non-crash info-only logs return false */
    mcode_android_log_entry ok_entries[2];
    CHECK(mcode_android_parse_logcat_line("12-25 10:00:01.000 I/App(1): Started", &ok_entries[0]));
    CHECK(mcode_android_parse_logcat_line("12-25 10:00:02.000 W/App(1): Slow frame", &ok_entries[1]));
    CHECK(!mcode_android_extract_last_crash(ok_entries, 2, crash, sizeof crash));
}

static void test_prompt_snippets_store_and_slug(void) {
    char cmd[64] = "";
    CHECK(mcode_snippet_slash_cmd("Review Staged Diff", cmd, sizeof cmd));
    CHECK_STR(cmd, "/review-staged-diff");
    CHECK(mcode_snippet_slash_cmd("/fix_tests", cmd, sizeof cmd));
    CHECK_STR(cmd, "/fix_tests");
    CHECK(mcode_snippet_slash_cmd("  Explain   Crash! ", cmd, sizeof cmd));
    CHECK_STR(cmd, "/explain-crash");
    CHECK(!mcode_snippet_slash_cmd("   ///   ", cmd, sizeof cmd));

    char dir[MCODE_PATH_MAX], db[MCODE_PATH_MAX];
    make_temp_dir(dir, sizeof dir, "snippets");
    snprintf(db, sizeof db, "%s/mcode.db", dir);

    char pid[MCODE_ID_MAX] = "";
    char g_id[MCODE_ID_MAX] = "";
    char p_id[MCODE_ID_MAX] = "";
    {
        mcode_store s;
        mcode_store_init(&s);
        mcode_project *proj = mcode_store_add_project(&s, dir, "SnipProj");
        CHECK(proj != NULL);
        if (proj) snprintf(pid, sizeof pid, "%s", proj->id);

        mcode_prompt_snippet *g = mcode_store_add_snippet(
            &s, "", "Review Diff", "Check staged diff for edge cases.");
        mcode_prompt_snippet *ps = mcode_store_add_snippet(
            &s, pid, "Run CTest", "Run ctest and summarize failures.");
        CHECK(g != NULL && ps != NULL);
        if (g) snprintf(g_id, sizeof g_id, "%s", g->id);
        if (ps) snprintf(p_id, sizeof p_id, "%s", ps->id);

        CHECK(mcode_store_update_snippet(&s, g_id, "", "Review Diff",
                                         "Check staged diff for bugs and missing tests."));
        CHECK(mcode_store_save(&s, db));
        mcode_store_free(&s);
    }

    {
        mcode_store s;
        mcode_store_init(&s);
        CHECK(mcode_store_load(&s, db));
        CHECK(s.snippet_count == 2);
        mcode_prompt_snippet *g = mcode_store_find_snippet(&s, g_id);
        mcode_prompt_snippet *ps = mcode_store_find_snippet(&s, p_id);
        CHECK(g != NULL && ps != NULL);
        if (g) {
            CHECK_STR(g->project_id, "");
            CHECK_STR(g->name, "Review Diff");
            CHECK(strstr(g->body, "missing tests") != NULL);
        }
        if (ps) {
            CHECK_STR(ps->project_id, pid);
            CHECK_STR(ps->name, "Run CTest");
        }

        /* Removing project cascades its project-scoped snippets while keeping global ones */
        CHECK(mcode_store_remove_project(&s, pid));
        CHECK(s.snippet_count == 1);
        CHECK(mcode_store_find_snippet(&s, p_id) == NULL);
        CHECK(mcode_store_find_snippet(&s, g_id) != NULL);

        CHECK(mcode_store_remove_snippet(&s, g_id));
        CHECK(s.snippet_count == 0);
        CHECK(mcode_store_save(&s, db));
        mcode_store_free(&s);
    }
}

static void test_ios_simulator_helpers(void) {
    char rt[MCODE_IOS_RUNTIME_MAX] = "";
    CHECK(mcode_ios_parse_runtime_label("com.apple.CoreSimulator.SimRuntime.iOS-18-2", rt, sizeof rt));
    CHECK_STR(rt, "iOS 18.2");
    CHECK(!mcode_ios_parse_runtime_label("com.apple.CoreSimulator.SimRuntime.watchOS-11-0", rt, sizeof rt));
    CHECK(!mcode_ios_parse_runtime_label("com.apple.CoreSimulator.SimRuntime.tvOS-18-0", rt, sizeof rt));

    const char *sim_json =
        "{\"devices\":{"
        "\"com.apple.CoreSimulator.SimRuntime.iOS-17-5\":["
        "  {\"udid\":\"11111111-1111-1111-1111-111111111111\",\"name\":\"iPhone 15\",\"state\":\"Shutdown\",\"isAvailable\":true},"
        "  {\"udid\":\"22222222-2222-2222-2222-222222222222\",\"name\":\"Old Unavail\",\"state\":\"Shutdown\",\"isAvailable\":false}"
        "],"
        "\"com.apple.CoreSimulator.SimRuntime.iOS-18-2\":["
        "  {\"udid\":\"33333333-3333-3333-3333-333333333333\",\"name\":\"iPhone 16 Pro\",\"state\":\"Booted\",\"isAvailable\":true},"
        "  {\"udid\":\"66666666-6666-6666-6666-666666666666\",\"name\":\"iPad (A16)\",\"state\":\"Shutdown\",\"isAvailable\":true},"
        "  {\"udid\":\"44444444-4444-4444-4444-444444444444\",\"name\":\"iPhone 16\",\"state\":\"Shutdown\",\"isAvailable\":true}"
        "],"
        "\"com.apple.CoreSimulator.SimRuntime.watchOS-11-0\":["
        "  {\"udid\":\"55555555-5555-5555-5555-555555555555\",\"name\":\"Apple Watch\",\"state\":\"Booted\",\"isAvailable\":true}"
        "]}}";
    mcode_ios_device devs[8];
    int dn = mcode_ios_parse_devices_json(sim_json, strlen(sim_json), devs, 8);
    CHECK(dn == 4);
    if (dn == 4) {
        CHECK_STR(devs[0].name, "iPhone 16 Pro");
        CHECK(devs[0].state == MCODE_IOS_DEV_BOOTED);
        CHECK_STR(devs[0].runtime, "iOS 18.2");
        CHECK_STR(devs[1].name, "iPhone 16");
        CHECK_STR(devs[1].runtime, "iOS 18.2");
        CHECK_STR(devs[2].name, "iPad (A16)");
        CHECK_STR(devs[2].runtime, "iOS 18.2");
        CHECK_STR(devs[3].name, "iPhone 15");
        CHECK_STR(devs[3].runtime, "iOS 17.5");
    }

    CHECK(mcode_ios_parse_appearance("dark\n") == MCODE_IOS_APPEARANCE_DARK);
    CHECK(mcode_ios_parse_appearance("  Light  ") == MCODE_IOS_APPEARANCE_LIGHT);
    CHECK(mcode_ios_parse_appearance("unknown") == MCODE_IOS_APPEARANCE_UNKNOWN);

    /* Log line parser + crash extraction */
    mcode_ios_log_entry skip_ent;
    CHECK(!mcode_ios_parse_log_line("Filtering the log data using \"type == 1024\"", &skip_ent));
    CHECK(!mcode_ios_parse_log_line("Timestamp               Ty Process[PID:TID]", &skip_ent));

    static const char *const k_ios_logs[] = {
        "2026-12-25 14:22:00.100 Df MyApp[101:202] Launched home screen",
        "2026-12-25 14:22:01.200 E  MyApp[101:202] Fatal error: Unexpectedly found nil while unwrapping an Optional value",
        "2026-12-25 14:22:01.201 F  MyApp[101:202] *** Terminating app due to uncaught exception 'NSRangeException'",
        "2026-12-25 14:22:01.202 E  MyApp[101:202] 0   CoreFoundation 0x00001234 __exceptionPreprocess + 164",
        "2026-12-25 14:22:03.000 Df SpringBoard[50:60] Idle tick",
    };
    mcode_ios_log_entry ilogs[5];
    int in = 0;
    for (size_t i = 0; i < sizeof k_ios_logs / sizeof k_ios_logs[0]; ++i) {
        CHECK(mcode_ios_parse_log_line(k_ios_logs[i], &ilogs[in]));
        ilogs[in].seq = (uint64_t)(in + 1);
        ++in;
    }
    CHECK(ilogs[0].level == 'I' && strcmp(ilogs[0].process, "MyApp") == 0);
    CHECK(ilogs[2].level == 'F');

    char icrash[4096] = "";
    CHECK(mcode_ios_extract_last_crash(ilogs, in, icrash, sizeof icrash));
    CHECK(strstr(icrash, "Fatal error: Unexpectedly found nil") != NULL);
    CHECK(strstr(icrash, "NSRangeException") != NULL);
    CHECK(strstr(icrash, "CoreFoundation") != NULL);
    CHECK(strstr(icrash, "SpringBoard") == NULL);

    /* Project detection & run command builder across frameworks */
    char root[MCODE_PATH_MAX];
    char sub[MCODE_PATH_MAX + 64];
    char ferr[128] = "";
    char cmd[2048] = "";

    make_temp_dir(root, sizeof root, "ios-flutter");
    snprintf(sub, sizeof sub, "%s/ios", root);
#ifdef _WIN32
    (void)_mkdir(sub);
    snprintf(sub, sizeof sub, "%s/ios/Runner.xcodeproj", root);
    (void)_mkdir(sub);
#else
    (void)mkdir(sub, 0755);
    snprintf(sub, sizeof sub, "%s/ios/Runner.xcodeproj", root);
    (void)mkdir(sub, 0755);
#endif
    CHECK(mcode_file_write(root, "pubspec.yaml", "name: demo\n", 11, ferr, sizeof ferr));
    CHECK(mcode_ios_detect_project(root) == MCODE_IOS_PROJ_FLUTTER);
    CHECK(mcode_ios_build_run_cmd(root, MCODE_IOS_PROJ_FLUTTER,
                                  "33333333-3333-3333-3333-333333333333", cmd, sizeof cmd));
    CHECK_STR(cmd, "flutter run -d '33333333-3333-3333-3333-333333333333'");
    /* Reject shell metacharacters in UDID and fall back cleanly */
    CHECK(mcode_ios_build_run_cmd(root, MCODE_IOS_PROJ_FLUTTER, "bad;rm -rf /", cmd, sizeof cmd));
    CHECK_STR(cmd, "flutter run");

    make_temp_dir(root, sizeof root, "ios-xcode");
    snprintf(sub, sizeof sub, "%s/DemoApp.xcodeproj", root);
#ifdef _WIN32
    (void)_mkdir(sub);
#else
    (void)mkdir(sub, 0755);
#endif
    CHECK(mcode_ios_detect_project(root) == MCODE_IOS_PROJ_XCODE);
    CHECK(mcode_ios_build_run_cmd(root, MCODE_IOS_PROJ_XCODE,
                                  "33333333-3333-3333-3333-333333333333", cmd, sizeof cmd));
    CHECK(strstr(cmd, "/bin/sh ") != NULL);
    CHECK(strstr(cmd, "run-v2.sh") != NULL);
    CHECK(strstr(cmd, "-project 'DemoApp.xcodeproj' 'DemoApp' '33333333-3333-3333-3333-333333333333'") != NULL);
    CHECK(strlen(cmd) < 640);
    /* Fallback without UDID still builds for iphonesimulator */
    CHECK(mcode_ios_build_run_cmd(root, MCODE_IOS_PROJ_XCODE, "", cmd, sizeof cmd));
    CHECK(strstr(cmd, "xcodebuild -project 'DemoApp.xcodeproj' -scheme 'DemoApp' -sdk iphonesimulator build") != NULL);

    /* Custom shared scheme name inside xcshareddata/xcschemes overrides container stem, skipping Tests */
    snprintf(sub, sizeof sub, "%s/DemoApp.xcodeproj/xcshareddata", root);
#ifdef _WIN32
    (void)_mkdir(sub);
    snprintf(sub, sizeof sub, "%s/DemoApp.xcodeproj/xcshareddata/xcschemes", root);
    (void)_mkdir(sub);
#else
    (void)mkdir(sub, 0755);
    snprintf(sub, sizeof sub, "%s/DemoApp.xcodeproj/xcshareddata/xcschemes", root);
    (void)mkdir(sub, 0755);
#endif
    CHECK(mcode_file_write(root, "DemoApp.xcodeproj/xcshareddata/xcschemes/AppTests.xcscheme",
                           "<Scheme/>", 9, ferr, sizeof ferr));
    CHECK(mcode_file_write(root, "DemoApp.xcodeproj/xcshareddata/xcschemes/MyCustomApp.xcscheme",
                           "<Scheme/>", 9, ferr, sizeof ferr));
    CHECK(mcode_ios_build_run_cmd(root, MCODE_IOS_PROJ_XCODE,
                                  "33333333-3333-3333-3333-333333333333", cmd, sizeof cmd));
    CHECK(strstr(cmd, "-project 'DemoApp.xcodeproj' 'MyCustomApp' '33333333-3333-3333-3333-333333333333'") != NULL);

    /* iOS log predicate builder, target detection, and getpwuid noise filtering */
    {
        char pred[256] = "";
        CHECK(mcode_ios_build_log_predicate("MyApp", "com.example.myapp", pred, sizeof pred));
        CHECK_STR(pred, "process == \"MyApp\" OR subsystem BEGINSWITH \"com.example.myapp\"");
        CHECK(mcode_ios_build_log_predicate("My\"Bad'App", "", pred, sizeof pred));
        CHECK_STR(pred, "process == \"MyBadApp\"");
        CHECK(mcode_ios_build_log_predicate("", "com.example.only", pred, sizeof pred));
        CHECK_STR(pred, "subsystem BEGINSWITH \"com.example.only\"");
        CHECK(!mcode_ios_build_log_predicate("", "", pred, sizeof pred));

        mcode_ios_log_entry noise;
        CHECK(!mcode_ios_parse_log_line("getpwuid_r did not find a match for uid 501", &noise));

        char det_proc[128] = "", det_bid[256] = "";
        CHECK(mcode_ios_detect_app_target(root, det_proc, sizeof det_proc, det_bid, sizeof det_bid));
        CHECK_STR(det_proc, "MyCustomApp");
    }

    /* Cross-platform workspace fingerprinting: deterministic, detects edits/additions/git HEAD,
     * ignores DerivedData & xcuserdata. */
    {
        char fp_dir[MCODE_PATH_MAX];
        make_temp_dir(fp_dir, sizeof fp_dir, "ios-fp");
        CHECK(mcode_file_write(fp_dir, "App.swift", "struct App {}\n", 14, ferr, sizeof ferr));
        uint64_t fp1 = mcode_ios_fingerprint_tree(fp_dir, true);
        uint64_t fp2 = mcode_ios_fingerprint_tree(fp_dir, true);
        CHECK(fp1 != 0 && fp1 == fp2);

        /* Ignored build dir changes do not change workspace fingerprint */
        char dd_sub[MCODE_PATH_MAX + 32];
        snprintf(dd_sub, sizeof dd_sub, "%s/DerivedData", fp_dir);
#ifdef _WIN32
        (void)_mkdir(dd_sub);
#else
        (void)mkdir(dd_sub, 0755);
#endif
        CHECK(mcode_file_write(dd_sub, "temp.o", "obj", 3, ferr, sizeof ferr));
        CHECK(mcode_ios_fingerprint_tree(fp_dir, true) == fp1);

        /* Source file edit invalidates ws fingerprint while preserving layout fingerprint */
        uint64_t lfp1 = mcode_ios_fingerprint_layout(fp_dir, true);
        CHECK(lfp1 != 0);
        CHECK(mcode_file_write(fp_dir, "App.swift", "struct App { let x = 1 }\n", 25, ferr, sizeof ferr));
        uint64_t fp3 = mcode_ios_fingerprint_tree(fp_dir, true);
        CHECK(fp3 != 0 && fp3 != fp1);
        CHECK(mcode_ios_fingerprint_layout(fp_dir, true) == lfp1);

        /* Adding/removing a file changes layout fingerprint (catches synchronized Xcode groups) */
        CHECK(mcode_file_write(fp_dir, "Extra.swift", "let extra = 1\n", 14, ferr, sizeof ferr));
        uint64_t lfp2 = mcode_ios_fingerprint_layout(fp_dir, true);
        CHECK(lfp2 != 0 && lfp2 != lfp1);
        char extra_p[MCODE_PATH_MAX + 32];
        snprintf(extra_p, sizeof extra_p, "%s/Extra.swift", fp_dir);
#ifdef _WIN32
        DeleteFileA(extra_p);
#else
        unlink(extra_p);
#endif
        CHECK(mcode_ios_fingerprint_layout(fp_dir, true) == lfp1);

        /* .git/HEAD change (branch switch) invalidates fingerprint while other .git files are skipped */
        char git_sub[MCODE_PATH_MAX + 32];
        snprintf(git_sub, sizeof git_sub, "%s/.git", fp_dir);
#ifdef _WIN32
        (void)_mkdir(git_sub);
#else
        (void)mkdir(git_sub, 0755);
#endif
        CHECK(mcode_file_write(git_sub, "HEAD", "ref: refs/heads/main\n", 21, ferr, sizeof ferr));
        uint64_t fp4 = mcode_ios_fingerprint_tree(fp_dir, true);
        CHECK(fp4 != 0 && fp4 != fp3);
        CHECK(mcode_file_write(git_sub, "HEAD", "ref: refs/heads/feature-fast\n", 29, ferr, sizeof ferr));
        CHECK(mcode_ios_fingerprint_tree(fp_dir, true) != fp4);
    }

#ifdef __APPLE__
    /* Execute the generated Xcode run command against mock xcodebuild/xcrun + real PlistBuddy
     * to verify:
     * 1) Run #1 builds with Xcode fast flags, resolves .app & bundle ID, uses atomic
     *    `simctl launch --terminate-running-process`, and writes the run cache.
     * 2) Run #2 with NO edits hits fast relaunch (skips xcodebuild & simctl install, retries
     *    install automatically if launch fails).
     * 3) Run #3 after editing a Swift file skips `-showBuildSettings` and `simctl bootstatus`.
     * 4) Run #4 after editing `project.pbxproj` re-runs `-showBuildSettings`. */
    {
        char old_cache[1024] = "";
        const char *ec = getenv("MCODE_IOS_CACHE_DIR");
        if (ec) snprintf(old_cache, sizeof old_cache, "%s", ec);

        char mdir[MCODE_PATH_MAX];
        make_temp_dir(mdir, sizeof mdir, "ios-run-exec");
        char cache_dir[MCODE_PATH_MAX + 32];
        char bin_dir[MCODE_PATH_MAX + 32];
        char app_dir[MCODE_PATH_MAX + 64];
        char log_file[MCODE_PATH_MAX + 32];
        char fail_once_flag[MCODE_PATH_MAX + 32];
        snprintf(cache_dir, sizeof cache_dir, "%s/cache", mdir);
        snprintf(bin_dir, sizeof bin_dir, "%s/bin", mdir);
        snprintf(app_dir, sizeof app_dir, "%s/Out Dir/My App.app", mdir);
        snprintf(log_file, sizeof log_file, "%s/calls.log", mdir);
        snprintf(fail_once_flag, sizeof fail_once_flag, "%s/fail_launch_once", mdir);
        (void)mkdir(cache_dir, 0755);
        (void)mkdir(bin_dir, 0755);
        snprintf(sub, sizeof sub, "%s/Out Dir", mdir);
        (void)mkdir(sub, 0755);
        (void)mkdir(app_dir, 0755);
        setenv("MCODE_IOS_CACHE_DIR", cache_dir, 1);

        CHECK(mcode_file_write(root, "DemoApp.xcodeproj/project.pbxproj", "// v1\n", 6, ferr, sizeof ferr));
        CHECK(mcode_file_write(root, "Main.swift", "let v = 1\n", 10, ferr, sizeof ferr));
        CHECK(mcode_file_write(app_dir, "Info.plist",
                               "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                               "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                               "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                               "<plist version=\"1.0\"><dict>"
                               "<key>CFBundleIdentifier</key><string>com.example.myapp</string>"
                               "<key>CFBundleExecutable</key><string>MyApp</string>"
                               "</dict></plist>\n",
                               306, ferr, sizeof ferr));
        CHECK(mcode_file_write(app_dir, "MyApp", "bin1", 4, ferr, sizeof ferr));

        char mock_xb[MCODE_PATH_MAX + 64];
        char mock_xc[MCODE_PATH_MAX + 64];
        snprintf(mock_xb, sizeof mock_xb, "%s/xcodebuild", bin_dir);
        snprintf(mock_xc, sizeof mock_xc, "%s/xcrun", bin_dir);
        FILE *fxb = fopen(mock_xb, "wb");
        CHECK(fxb != NULL);
        if (fxb) {
            fprintf(fxb,
                    "#!/bin/sh\n"
                    "printf 'xcodebuild: %%s\\n' \"$*\" >> '%s'\n"
                    "for arg in \"$@\"; do\n"
                    "  if [ \"$arg\" = \"-showBuildSettings\" ]; then\n"
                    "    printf 'Build settings for action build and target HelperKit:\\n'\n"
                    "    printf '    FULL_PRODUCT_NAME = HelperKit.framework\\n'\n"
                    "    printf '    TARGET_BUILD_DIR = %s/Out Dir\\n'\n"
                    "    printf 'Build settings for action build and target MyApp:\\n'\n"
                    "    printf '    FULL_PRODUCT_NAME = My App.app\\n'\n"
                    "    printf '    TARGET_BUILD_DIR = %s/Out Dir\\n'\n"
                    "    exit 0\n"
                    "  fi\n"
                    "done\n"
                    "exit 0\n",
                    log_file, mdir, mdir);
            fclose(fxb);
            (void)chmod(mock_xb, 0755);
        }
        FILE *fxc = fopen(mock_xc, "wb");
        CHECK(fxc != NULL);
        if (fxc) {
            fprintf(fxc,
                    "#!/bin/sh\n"
                    "if [ \"$1\" = \"--find\" ] && [ \"$2\" = \"simctl\" ]; then echo '%s'; exit 0; fi\n"
                    "if [ \"$1\" = \"simctl\" ] && [ \"$2\" = \"list\" ]; then\n"
                    "  printf '{\"devices\":{\"com.apple.CoreSimulator.SimRuntime.iOS-26-3\":["
                    "{\"udid\":\"33333333-3333-3333-3333-333333333333\",\"name\":\"iPhone 17\",\"state\":\"Booted\",\"isAvailable\":true}"
                    "]}}\\n'\n"
                    "  exit 0\n"
                    "fi\n"
                    "if [ \"$1\" = \"simctl\" ] && [ \"$2\" = \"spawn\" ] && [ \"$4\" = \"log\" ]; then\n"
                    "  printf 'xcrun: %%s\\n' \"$*\" >> '%s'\n"
                    "  case \"$*\" in\n"
                    "    *--predicate*)\n"
                    "      printf '2026-12-29 12:00:00.100 Df MyApp[900:1] Filtered iOS app log\\n'\n"
                    "      ;;\n"
                    "    *)\n"
                    "      printf '2026-12-29 12:00:00.200 Df SpringBoard[100:1] Unfiltered system log\\n'\n"
                    "      ;;\n"
                    "  esac\n"
                    "  sleep 1\n"
                    "  exit 0\n"
                    "fi\n"
                    "printf 'xcrun: %%s\\n' \"$*\" >> '%s'\n"
                    "if [ \"$1\" = \"simctl\" ] && [ \"$2\" = \"launch\" ] && [ -f '%s' ]; then\n"
                    "  rm -f '%s'\n"
                    "  echo 'Application not found' >&2\n"
                    "  exit 1\n"
                    "fi\n"
                    "exit 0\n",
                    mock_xc, log_file, log_file, fail_once_flag, fail_once_flag);
            fclose(fxc);
            (void)chmod(mock_xc, 0755);
        }

        const char *old_path = getenv("PATH");
        char new_path[4096];
        snprintf(new_path, sizeof new_path, "%s:%s", bin_dir, old_path ? old_path : "/usr/bin:/bin");
        char env_path[4128];
        snprintf(env_path, sizeof env_path, "PATH=%s", new_path);
        char env_cache[MCODE_PATH_MAX + 64];
        snprintf(env_cache, sizeof env_cache, "MCODE_IOS_CACHE_DIR=%s", cache_dir);
        const char *envp[] = { env_path, env_cache, NULL };

        /* Run #1: cold build populates cache */
        CHECK(mcode_ios_build_run_cmd(root, MCODE_IOS_PROJ_XCODE,
                                      "33333333-3333-3333-3333-333333333333", cmd, sizeof cmd));
        const char *sh_argv[] = { "/bin/sh", "-c", cmd, NULL };
        int rc = -1;
        char *out = NULL;
        CHECK(mcode_proc_run_capture_env(sh_argv, root, envp, true, &rc, &out, NULL));
        CHECK(rc == 0);
        free(out);

        char calls[4096] = "";
        read_small_file(log_file, calls, sizeof calls);
        CHECK(strstr(calls, "xcodebuild: -project DemoApp.xcodeproj -scheme MyCustomApp -destination platform=iOS Simulator,id=33333333-3333-3333-3333-333333333333 ONLY_ACTIVE_ARCH=YES COMPILER_INDEX_STORE_ENABLE=NO ENABLE_PREVIEWS=NO DEBUG_INFORMATION_FORMAT=dwarf build") != NULL);
        CHECK(strstr(calls, "-showBuildSettings") != NULL);
        CHECK(strstr(calls, "xcrun: simctl bootstatus 33333333-3333-3333-3333-333333333333 -b") != NULL);
        char expected_install[MCODE_PATH_MAX + 128];
        snprintf(expected_install, sizeof expected_install,
                 "xcrun: simctl install 33333333-3333-3333-3333-333333333333 %s", app_dir);
        CHECK(strstr(calls, expected_install) != NULL);
        CHECK(strstr(calls, "xcrun: simctl launch --terminate-running-process 33333333-3333-3333-3333-333333333333 com.example.myapp") != NULL);

        /* Run #2 (no edits): fast relaunch skips xcodebuild AND simctl install */
        char cap_app[MCODE_PATH_MAX] = "", cap_bid[256] = "";
        bool needs_inst = true;
        CHECK(mcode_ios_can_fast_relaunch(root, "33333333-3333-3333-3333-333333333333",
                                          cap_app, sizeof cap_app, cap_bid, sizeof cap_bid,
                                          &needs_inst));
        CHECK_STR(cap_app, app_dir);
        CHECK_STR(cap_bid, "com.example.myapp");
        CHECK(!needs_inst);

        /* Different UDID still skips xcodebuild, but marks needs_install = true */
        bool other_needs_inst = false;
        CHECK(mcode_ios_can_fast_relaunch(root, "44444444-4444-4444-4444-444444444444",
                                          NULL, 0, NULL, 0, &other_needs_inst));
        CHECK(other_needs_inst);

        /* Exercise mcode_ios_try_fast_relaunch against mock xcrun (skips install, then tests
         * Xcode's retry-with-install fallback when launch fails) */
        {
            char old_xc[1024] = "";
            const char *ox = getenv("MCODE_IOS_XCRUN_BIN");
            if (ox) snprintf(old_xc, sizeof old_xc, "%s", ox);
            setenv("MCODE_IOS_XCRUN_BIN", mock_xc, 1);

            mcode_ios_mgr *mgr = mcode_ios_create();
            CHECK(mgr != NULL);
            if (mgr) {
                unlink(log_file);
                CHECK(mcode_ios_try_fast_relaunch(mgr, root, "33333333-3333-3333-3333-333333333333"));
                mcode_ios_snapshot sn;
                bool done = false;
                for (int wi = 0; wi < 120; ++wi) {
                    mcode_ios_get_snapshot(mgr, &sn);
                    if (!sn.launching && sn.app_run_status_seq > 0) { done = true; break; }
                    usleep(15000);
                }
                CHECK(done && sn.app_run_status_ok);
                CHECK(strstr(sn.app_run_status, "Relaunched MyCustomApp on Simulator") != NULL);
                CHECK(sn.status_seq == 0);
                CHECK_STR(sn.log_app_name, "MyApp");
                CHECK_STR(sn.log_bundle_id, "com.example.myapp");

                /* Enabling iOS logs while app filter is set passes --predicate to log stream */
                mcode_ios_set_active(mgr, true);
                mcode_ios_set_log_enabled(mgr, true);
                mcode_ios_log_entry ilogs[8];
                int ilc = 0;
                for (int wi = 0; wi < 120; ++wi) {
                    ilc = mcode_ios_copy_log(mgr, ilogs, 8, NULL);
                    if (ilc >= 1 && strcmp(ilogs[0].process, "MyApp") == 0) break;
                    usleep(15000);
                }
                CHECK(ilc >= 1);
                if (ilc >= 1) {
                    CHECK_STR(ilogs[0].process, "MyApp");
                    CHECK_STR(ilogs[0].msg, "Filtered iOS app log");
                }
                /* Clearing app filter restores unfiltered system logs */
                mcode_ios_set_log_app(mgr, "", "");
                ilc = 0;
                for (int wi = 0; wi < 120; ++wi) {
                    ilc = mcode_ios_copy_log(mgr, ilogs, 8, NULL);
                    if (ilc >= 1 && strcmp(ilogs[0].process, "SpringBoard") == 0) break;
                    usleep(15000);
                }
                CHECK(ilc >= 1 && strcmp(ilogs[0].process, "SpringBoard") == 0);
                mcode_ios_set_log_enabled(mgr, false);
                mcode_ios_set_active(mgr, false);

                /* Console PTY captures Swift print() / Fatal error stdout even before logs open */
                mcode_ios_clear_log(mgr);
                char pty_path[128] = "";
                CHECK(mcode_ios_get_console_pty(mgr, "MyApp", pty_path, sizeof pty_path));
                CHECK(pty_path[0] == '/');
                FILE *pf = fopen(pty_path, "wb");
                CHECK(pf != NULL);
                if (pf) {
                    fputs("ContentView appeared mzgs\nFatal error: boom\n", pf);
                    fflush(pf);
                    fclose(pf);
                }
                ilc = 0;
                for (int wi = 0; wi < 100; ++wi) {
                    ilc = mcode_ios_copy_log(mgr, ilogs, 8, NULL);
                    if (ilc >= 2) break;
                    usleep(15000);
                }
                CHECK(ilc >= 2);
                if (ilc >= 2) {
                    CHECK(ilogs[0].level == 'I');
                    CHECK_STR(ilogs[0].process, "MyApp");
                    CHECK_STR(ilogs[0].msg, "ContentView appeared mzgs");
                    CHECK(ilogs[1].level == 'F');
                    CHECK_STR(ilogs[1].msg, "Fatal error: boom");
                }

                memset(calls, 0, sizeof calls);
                read_small_file(log_file, calls, sizeof calls);
                CHECK(strstr(calls, "xcodebuild:") == NULL);
                CHECK(strstr(calls, "simctl install") == NULL);
                CHECK(strstr(calls, "xcrun: simctl launch --terminate-running-process 33333333-3333-3333-3333-333333333333 com.example.myapp") != NULL);

                /* Simulate app uninstalled externally: launch fails once -> auto install + retry */
                uint64_t prev_seq = sn.app_run_status_seq;
                unlink(log_file);
                CHECK(mcode_file_write(mdir, "fail_launch_once", "1", 1, ferr, sizeof ferr));
                CHECK(mcode_ios_try_fast_relaunch(mgr, root, "33333333-3333-3333-3333-333333333333"));
                done = false;
                for (int wi = 0; wi < 120; ++wi) {
                    mcode_ios_get_snapshot(mgr, &sn);
                    if (!sn.launching && sn.app_run_status_seq > prev_seq) { done = true; break; }
                    usleep(15000);
                }
                CHECK(done && sn.app_run_status_ok);
                memset(calls, 0, sizeof calls);
                read_small_file(log_file, calls, sizeof calls);
                CHECK(strstr(calls, expected_install) != NULL);
                CHECK(strstr(calls, "simctl launch --terminate-running-process") != NULL);

                mcode_ios_destroy(mgr);
            }

            if (old_xc[0]) setenv("MCODE_IOS_XCRUN_BIN", old_xc, 1);
            else unsetenv("MCODE_IOS_XCRUN_BIN");
        }

        /* Run #3 (Swift source edited): fast relaunch declines, incremental build skips
         * BOTH `-showBuildSettings` AND `simctl bootstatus` when already booted */
        CHECK(mcode_file_write(root, "Main.swift", "let v = 2\n", 10, ferr, sizeof ferr));
        CHECK(!mcode_ios_can_fast_relaunch(root, "33333333-3333-3333-3333-333333333333",
                                           NULL, 0, NULL, 0, NULL));
        unlink(log_file);
        char cmd3[4096] = "";
        CHECK(mcode_ios_build_run_cmd_ex(root, MCODE_IOS_PROJ_XCODE,
                                         "33333333-3333-3333-3333-333333333333",
                                         true, false, cmd3, sizeof cmd3));
        const char *sh_argv3[] = { "/bin/sh", "-c", cmd3, NULL };
        out = NULL;
        CHECK(mcode_proc_run_capture_env(sh_argv3, root, envp, true, &rc, &out, NULL));
        CHECK(rc == 0);
        free(out);
        memset(calls, 0, sizeof calls);
        read_small_file(log_file, calls, sizeof calls);
        CHECK(strstr(calls, "ONLY_ACTIVE_ARCH=YES") != NULL);
        CHECK(strstr(calls, "-showBuildSettings") == NULL);
        CHECK(strstr(calls, "simctl bootstatus") == NULL);
        CHECK(strstr(calls, "simctl launch --terminate-running-process") != NULL);

        /* Run #4 (project.pbxproj edited): invalidates proj_fp -> re-runs `-showBuildSettings` */
        CHECK(mcode_file_write(root, "DemoApp.xcodeproj/project.pbxproj", "// v2 edited\n", 13, ferr, sizeof ferr));
        unlink(log_file);
        CHECK(mcode_ios_build_run_cmd_ex(root, MCODE_IOS_PROJ_XCODE,
                                         "33333333-3333-3333-3333-333333333333",
                                         true, false, cmd3, sizeof cmd3));
        const char *sh_argv4[] = { "/bin/sh", "-c", cmd3, NULL };
        out = NULL;
        CHECK(mcode_proc_run_capture_env(sh_argv4, root, envp, true, &rc, &out, NULL));
        CHECK(rc == 0);
        free(out);
        memset(calls, 0, sizeof calls);
        read_small_file(log_file, calls, sizeof calls);
        CHECK(strstr(calls, "-showBuildSettings") != NULL);

        /* Explicit cache invalidation forces full rebuild on next Run */
        mcode_ios_invalidate_run_cache(root);
        CHECK(!mcode_ios_can_fast_relaunch(root, "33333333-3333-3333-3333-333333333333",
                                           NULL, 0, NULL, 0, NULL));

        /* Persistent SWBBuildService (swbuild) fast incremental build path:
         * 1) Run #1 populates cache with layout_fp, pif_path (via -dumpPIF), and build-request.json.
         * 2) Edit #1 & Edit #2 reuse the SAME persistent swbuild daemon PID (1 createSession total).
         * 3) Swift compile error reports File.swift:line: msg without losing warm session or cache.
         * 4) Fixing error rebuilds in the same session and clears error.
         * 5) Adding a new file changes layout_fp -> declines swbuild so xcodebuild refreshes PIF.
         * 6) swbuild crash triggers fallback_seq so UI seamlessly runs xcodebuild. */
        {
            char dd_dir[MCODE_PATH_MAX + 64];
            char dd_build[MCODE_PATH_MAX + 96];
            char dd_prod[MCODE_PATH_MAX + 128];
            char dd_cfg[MCODE_PATH_MAX + 160];
            char dd_app[MCODE_PATH_MAX + 192];
            char dd_inter[MCODE_PATH_MAX + 128];
            char dd_xcbd[MCODE_PATH_MAX + 160];
            char dd_bd[MCODE_PATH_MAX + 192];
            char swb_bin[MCODE_PATH_MAX + 64];
            char swb_log[MCODE_PATH_MAX + 64];
            char swb_err_flag[MCODE_PATH_MAX + 64];
            char swb_crash_flag[MCODE_PATH_MAX + 64];
            snprintf(dd_dir, sizeof dd_dir, "%s/MockDD", mdir);
            snprintf(dd_build, sizeof dd_build, "%s/Build", dd_dir);
            snprintf(dd_prod, sizeof dd_prod, "%s/Products", dd_build);
            snprintf(dd_cfg, sizeof dd_cfg, "%s/Debug-iphonesimulator", dd_prod);
            snprintf(dd_app, sizeof dd_app, "%s/My App.app", dd_cfg);
            snprintf(dd_inter, sizeof dd_inter, "%s/Intermediates.noindex", dd_build);
            snprintf(dd_xcbd, sizeof dd_xcbd, "%s/XCBuildData", dd_inter);
            snprintf(dd_bd, sizeof dd_bd, "%s/abc123.xcbuilddata", dd_xcbd);
            snprintf(swb_bin, sizeof swb_bin, "%s/swbuild", bin_dir);
            snprintf(swb_log, sizeof swb_log, "%s/swb.log", mdir);
            snprintf(swb_err_flag, sizeof swb_err_flag, "%s/swb_fail", mdir);
            snprintf(swb_crash_flag, sizeof swb_crash_flag, "%s/swb_crash", mdir);
            (void)mkdir(dd_dir, 0755);
            (void)mkdir(dd_build, 0755);
            (void)mkdir(dd_prod, 0755);
            (void)mkdir(dd_cfg, 0755);
            (void)mkdir(dd_app, 0755);
            (void)mkdir(dd_inter, 0755);
            (void)mkdir(dd_xcbd, 0755);
            (void)mkdir(dd_bd, 0755);

            CHECK(mcode_file_write(dd_app, "Info.plist",
                                   "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                                   "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                                   "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                                   "<plist version=\"1.0\"><dict>"
                                   "<key>CFBundleIdentifier</key><string>com.example.myapp</string>"
                                   "<key>CFBundleExecutable</key><string>MyApp</string>"
                                   "</dict></plist>\n",
                                   306, ferr, sizeof ferr));
            CHECK(mcode_file_write(dd_app, "MyApp", "v0", 2, ferr, sizeof ferr));
            CHECK(mcode_file_write(dd_bd, "build-request.json",
                                   "{\"parameters\":{\"activeRunDestination\":{\"platform\":\"iphonesimulator\"}}}\n",
                                   75, ferr, sizeof ferr));
            /* Even if Xcode also left a newer macosx build-request.json in XCBuildData,
             * run-v2.sh must pick the iphonesimulator one and snapshot it into cache_dir. */
            char dd_bd_mac[MCODE_PATH_MAX + 192];
            snprintf(dd_bd_mac, sizeof dd_bd_mac, "%s/mac999.xcbuilddata", dd_xcbd);
            (void)mkdir(dd_bd_mac, 0755);
            CHECK(mcode_file_write(dd_bd_mac, "build-request.json",
                                   "{\"parameters\":{\"activeRunDestination\":{\"platform\":\"macosx\"}}}\n",
                                   66, ferr, sizeof ferr));

            /* Update mock xcodebuild to point at MockDD and handle -dumpPIF */
            FILE *fxb2 = fopen(mock_xb, "wb");
            CHECK(fxb2 != NULL);
            if (fxb2) {
                fprintf(fxb2,
                        "#!/bin/sh\n"
                        "printf 'xcodebuild: %%s\\n' \"$*\" >> '%s'\n"
                        "prev=''\n"
                        "for arg in \"$@\"; do\n"
                        "  if [ \"$prev\" = \"-dumpPIF\" ]; then\n"
                        "    printf '[{\"type\":\"workspace\"}]\\n' > \"$arg\"\n"
                        "    exit 0\n"
                        "  fi\n"
                        "  if [ \"$arg\" = \"-showBuildSettings\" ]; then\n"
                        "    printf 'Build settings for action build and target MyApp:\\n'\n"
                        "    printf '    FULL_PRODUCT_NAME = My App.app\\n'\n"
                        "    printf '    TARGET_BUILD_DIR = %s\\n'\n"
                        "    exit 0\n"
                        "  fi\n"
                        "  prev=\"$arg\"\n"
                        "done\n"
                        "exit 0\n",
                        log_file, dd_cfg);
                fclose(fxb2);
                (void)chmod(mock_xb, 0755);
            }

            FILE *fsw = fopen(swb_bin, "wb");
            CHECK(fsw != NULL);
            if (fsw) {
                fprintf(fsw,
                        "#!/bin/sh\n"
                        "n=0\n"
                        "while IFS= read -r line; do\n"
                        "  case \"$line\" in\n"
                        "    createSession*)\n"
                        "      printf 'pid=%%s cmd=createSession\\n' \"$$\" >> '%s'\n"
                        "      printf 'S0\\n'\n"
                        "      ;;\n"
                        "    build*)\n"
                        "      n=$((n+1))\n"
                        "      printf 'pid=%%s cmd=build n=%%s line=%%s\\n' \"$$\" \"$n\" \"$line\" >> '%s'\n"
                        "      if [ -f '%s' ]; then\n"
                        "        exit 1\n"
                        "      elif [ -f '%s' ]; then\n"
                        "        printf '{\"kind\":\"taskStarted\"}\\n'\n"
                        "        printf '{\"kind\":\"error\",\"location\":{\"path\":\"/tmp/Main.swift\",\"line\":12,\"column\":5},\"locationContext\":{\"locationType\":\"task\"},\"message\":\"cannot find oops in scope\"}\\n'\n"
                        "        printf '{\"kind\":\"error\",\"location\":{\"path\":\"/tmp/Other.swift\",\"line\":24,\"column\":9},\"locationContext\":{\"locationType\":\"task\"},\"message\":\"type Int has no member bogus\"}\\n'\n"
                        "        printf '{\"kind\":\"buildCompleted\",\"result\":\"failed\"}\\n'\n"
                        "      else\n"
                        "        printf 'bin-%%s-%%s\\n' \"$$\" \"$n\" > '%s/MyApp'\n"
                        "        printf '{\"kind\":\"taskStarted\"}\\n'\n"
                        "        printf '{\"kind\":\"buildCompleted\",\"result\":\"ok\"}\\n'\n"
                        "      fi\n"
                        "      ;;\n"
                        "    isAlive*)\n"
                        "      printf 'is alive? yes\\n'\n"
                        "      ;;\n"
                        "    quit*|exit*)\n"
                        "      exit 0\n"
                        "      ;;\n"
                        "  esac\n"
                        "done\n",
                        swb_log, swb_log, swb_crash_flag, swb_err_flag, dd_app);
                fclose(fsw);
                (void)chmod(swb_bin, 0755);
            }

            /* Seed via run-v2.sh -> should auto-dump PIF & store req_path + layout_fp */
            unlink(log_file);
            char seed_swb_cmd[4096] = "";
            CHECK(mcode_ios_build_run_cmd_ex(root, MCODE_IOS_PROJ_XCODE,
                                             "33333333-3333-3333-3333-333333333333",
                                             true, false, seed_swb_cmd, sizeof seed_swb_cmd));
            const char *sw_argv[] = { "/bin/sh", "-c", seed_swb_cmd, NULL };
            out = NULL;
            CHECK(mcode_proc_run_capture_env(sw_argv, root, envp, true, &rc, &out, NULL));
            CHECK(rc == 0);
            free(out);
            memset(calls, 0, sizeof calls);
            read_small_file(log_file, calls, sizeof calls);
            CHECK(strstr(calls, "-dumpPIF") != NULL);

            char old_xc[1024] = "", old_swb[1024] = "";
            const char *ox = getenv("MCODE_IOS_XCRUN_BIN");
            const char *os = getenv("MCODE_IOS_SWBUILD_BIN");
            if (ox) snprintf(old_xc, sizeof old_xc, "%s", ox);
            if (os) snprintf(old_swb, sizeof old_swb, "%s", os);
            setenv("MCODE_IOS_XCRUN_BIN", mock_xc, 1);
            setenv("MCODE_IOS_SWBUILD_BIN", swb_bin, 1);

            mcode_ios_mgr *smgr = mcode_ios_create();
            CHECK(smgr != NULL);
            if (smgr) {
                /* Edit #1: fast incremental build via persistent swbuild + install + launch */
                CHECK(mcode_file_write(root, "Main.swift", "let v = 10\n", 11, ferr, sizeof ferr));
                CHECK(!mcode_ios_can_fast_relaunch(root, "33333333-3333-3333-3333-333333333333",
                                                   NULL, 0, NULL, 0, NULL));
                unlink(log_file);
                unlink(swb_log);
                CHECK(mcode_ios_try_fast_relaunch(smgr, root, "33333333-3333-3333-3333-333333333333"));
                mcode_ios_snapshot sn;
                bool done = false;
                for (int wi = 0; wi < 160; ++wi) {
                    mcode_ios_get_snapshot(smgr, &sn);
                    if (!sn.launching && sn.app_run_status_seq > 0) { done = true; break; }
                    usleep(15000);
                }
                CHECK(done && sn.app_run_status_ok);
                CHECK(strstr(sn.app_run_status, "Built & relaunched MyCustomApp on Simulator") != NULL);
                CHECK(sn.fallback_seq == 0);
                memset(calls, 0, sizeof calls);
                read_small_file(log_file, calls, sizeof calls);
                CHECK(strstr(calls, "xcodebuild:") == NULL);
                CHECK(strstr(calls, "simctl install") != NULL);
                CHECK(strstr(calls, "simctl launch --terminate-running-process") != NULL);

                /* Edit #2: reuses the SAME persistent swbuild daemon (only 1 createSession!) */
                uint64_t prev_seq = sn.app_run_status_seq;
                CHECK(mcode_file_write(root, "Main.swift", "let v = 200\n", 12, ferr, sizeof ferr));
                CHECK(mcode_ios_try_fast_relaunch(smgr, root, "33333333-3333-3333-3333-333333333333"));
                done = false;
                for (int wi = 0; wi < 160; ++wi) {
                    mcode_ios_get_snapshot(smgr, &sn);
                    if (!sn.launching && sn.app_run_status_seq > prev_seq) { done = true; break; }
                    usleep(15000);
                }
                CHECK(done && sn.app_run_status_ok);
                char slog[4096] = "";
                read_small_file(swb_log, slog, sizeof slog);
                const char *first_cs = strstr(slog, "cmd=createSession");
                CHECK(first_cs != NULL);
                CHECK(first_cs && strstr(first_cs + 17, "cmd=createSession") == NULL);
                CHECK(strstr(slog, "cmd=build n=1") != NULL);
                CHECK(strstr(slog, "cmd=build n=2") != NULL);

                /* Edit #3 with compiler errors: collects ALL diagnostics without polluting sn.error, keeps session warm, no fallback */
                prev_seq = sn.app_run_status_seq;
                CHECK(mcode_file_write(root, "Main.swift", "let v = oops\n", 13, ferr, sizeof ferr));
                CHECK(mcode_file_write(mdir, "swb_fail", "1", 1, ferr, sizeof ferr));
                CHECK(mcode_ios_try_fast_relaunch(smgr, root, "33333333-3333-3333-3333-333333333333"));
                done = false;
                for (int wi = 0; wi < 160; ++wi) {
                    mcode_ios_get_snapshot(smgr, &sn);
                    if (!sn.launching && sn.app_run_status_seq > prev_seq) { done = true; break; }
                    usleep(15000);
                }
                CHECK(done && !sn.app_run_status_ok);
                CHECK(sn.fallback_seq == 0);
                CHECK(strstr(sn.app_run_status, "Main.swift:12: cannot find oops in scope") != NULL);
                CHECK(sn.error[0] == '\0');
                {
                    char *elog = mcode_ios_copy_run_error_log(smgr);
                    CHECK(elog != NULL);
                    if (elog) {
                        CHECK(strstr(elog, "Main.swift:12: cannot find oops in scope") != NULL);
                        CHECK(strstr(elog, "Other.swift:24: type Int has no member bogus") != NULL);
                        free(elog);
                    }
                }

                /* Fix error: rebuilds in SAME warm swbuild session (n=4), succeeds & clears error log */
                prev_seq = sn.app_run_status_seq;
                unlink(swb_err_flag);
                CHECK(mcode_file_write(root, "Main.swift", "let v = 3000\n", 13, ferr, sizeof ferr));
                CHECK(mcode_ios_try_fast_relaunch(smgr, root, "33333333-3333-3333-3333-333333333333"));
                done = false;
                for (int wi = 0; wi < 160; ++wi) {
                    mcode_ios_get_snapshot(smgr, &sn);
                    if (!sn.launching && sn.app_run_status_seq > prev_seq) { done = true; break; }
                    usleep(15000);
                }
                CHECK(done && sn.app_run_status_ok);
                CHECK(sn.error[0] == '\0');
                {
                    char *elog = mcode_ios_copy_run_error_log(smgr);
                    CHECK(elog == NULL);
                    free(elog);
                }
                memset(slog, 0, sizeof slog);
                read_small_file(swb_log, slog, sizeof slog);
                CHECK(strstr(slog, "cmd=build n=4") != NULL);
                first_cs = strstr(slog, "cmd=createSession");
                CHECK(first_cs && strstr(first_cs + 17, "cmd=createSession") == NULL);

                /* Adding a new file changes layout_fp -> declines swbuild so xcodebuild updates PIF */
                CHECK(mcode_file_write(root, "AddedFile.swift", "struct S {}\n", 12, ferr, sizeof ferr));
                CHECK(!mcode_ios_try_fast_relaunch(smgr, root, "33333333-3333-3333-3333-333333333333"));
                char added_p[MCODE_PATH_MAX + 32];
                snprintf(added_p, sizeof added_p, "%s/AddedFile.swift", root);
                unlink(added_p);

                /* Crash in swbuild triggers seamless fallback_seq for UI xcodebuild dispatch */
                uint64_t prev_fb = sn.fallback_seq;
                CHECK(mcode_file_write(root, "Main.swift", "let v = 40000\n", 14, ferr, sizeof ferr));
                CHECK(mcode_file_write(mdir, "swb_crash", "1", 1, ferr, sizeof ferr));
                CHECK(mcode_ios_try_fast_relaunch(smgr, root, "33333333-3333-3333-3333-333333333333"));
                done = false;
                for (int wi = 0; wi < 160; ++wi) {
                    mcode_ios_get_snapshot(smgr, &sn);
                    if (!sn.launching && sn.fallback_seq > prev_fb) { done = true; break; }
                    usleep(15000);
                }
                CHECK(done && sn.fallback_seq == prev_fb + 1);
                CHECK_STR(sn.fallback_workdir, root);

                mcode_ios_destroy(smgr);
            }

            if (old_xc[0]) setenv("MCODE_IOS_XCRUN_BIN", old_xc, 1);
            else unsetenv("MCODE_IOS_XCRUN_BIN");
            if (old_swb[0]) setenv("MCODE_IOS_SWBUILD_BIN", old_swb, 1);
            else unsetenv("MCODE_IOS_SWBUILD_BIN");
        }

        if (old_cache[0]) setenv("MCODE_IOS_CACHE_DIR", old_cache, 1);
        else unsetenv("MCODE_IOS_CACHE_DIR");
    }
#endif

    CHECK(mcode_ios_is_media_path("/tmp/photo.HEIC"));
    CHECK(mcode_ios_is_media_path("/tmp/clip.mp4"));
    CHECK(!mcode_ios_is_media_path("/tmp/readme.txt"));

    /* HID ASCII mapping & viewport coordinate mapping */
    uint32_t hid_u = 0;
    bool hid_sh = false;
    CHECK(mcode_ios_ascii_to_hid('a', &hid_u, &hid_sh) && hid_u == 0x04u && !hid_sh);
    CHECK(mcode_ios_ascii_to_hid('Z', &hid_u, &hid_sh) && hid_u == 0x1Du && hid_sh);
    CHECK(mcode_ios_ascii_to_hid('0', &hid_u, &hid_sh) && hid_u == 0x27u && !hid_sh);
    CHECK(mcode_ios_ascii_to_hid('@', &hid_u, &hid_sh) && hid_u == 0x1Fu && hid_sh);
    CHECK(mcode_ios_ascii_to_hid('\n', &hid_u, &hid_sh) && hid_u == 0x28u && !hid_sh);
    CHECK(!mcode_ios_ascii_to_hid(0xC3u, &hid_u, &hid_sh));

    float nx = -1.0f, ny = -1.0f;
    mcode_ios_map_point(100.0f, 50.0f, 200.0f, 400.0f, 200.0f, 250.0f, &nx, &ny);
    CHECK(nx > 0.49f && nx < 0.51f && ny > 0.49f && ny < 0.51f);
    mcode_ios_map_point(100.0f, 50.0f, 200.0f, 400.0f, 50.0f, 999.0f, &nx, &ny);
    CHECK(nx == 0.0f && ny == 1.0f);
}

static void test_emulator_and_ios_detached_shutdown(void) {
#ifndef _WIN32
    /* 1. Android: detached shutdown closes Mcode-launched emulator without blocking destroy,
     *    and leaves externally-running emulators untouched. */
    {
        char old_adb[1024] = "", old_emu[1024] = "", old_gdir[1024] = "";
        const char *ea = getenv("MCODE_ANDROID_ADB");
        const char *ee = getenv("MCODE_ANDROID_EMULATOR");
        const char *eg = getenv("MCODE_ANDROID_GRPC_DIR");
        if (ea) snprintf(old_adb, sizeof old_adb, "%s", ea);
        if (ee) snprintf(old_emu, sizeof old_emu, "%s", ee);
        if (eg) snprintf(old_gdir, sizeof old_gdir, "%s", eg);

        char tdir[MCODE_PATH_MAX];
        make_temp_dir(tdir, sizeof tdir, "emushut");
        char adb_path[MCODE_PATH_MAX + 32];
        char emu_path[MCODE_PATH_MAX + 32];
        char log_path[MCODE_PATH_MAX + 32];
        char pid_path[MCODE_PATH_MAX + 32];
        char gdir[MCODE_PATH_MAX + 32];
        snprintf(adb_path, sizeof adb_path, "%s/adb", tdir);
        snprintf(emu_path, sizeof emu_path, "%s/emulator", tdir);
        snprintf(log_path, sizeof log_path, "%s/log.txt", tdir);
        snprintf(pid_path, sizeof pid_path, "%s/emu.pid", tdir);
        snprintf(gdir, sizeof gdir, "%s/g", tdir);
        (void)mkdir(gdir, 0755);

        FILE *af = fopen(adb_path, "wb");
        CHECK(af != NULL);
        if (af) {
            fprintf(af,
                    "#!/bin/sh\n"
                    "if [ \"$1\" = \"devices\" ]; then\n"
                    "  printf 'List of devices attached\\n'\n"
                    "  printf 'emulator-5556\\tdevice model:External\\n'\n"
                    "  if [ -f '%s' ]; then\n"
                    "    printf 'emulator-5554\\tdevice model:CloseTest\\n'\n"
                    "  fi\n"
                    "  exit 0\n"
                    "fi\n"
                    "if [ \"$1\" = \"-s\" ] && [ \"$3\" = \"emu\" ] && [ \"$4\" = \"avd\" ]; then\n"
                    "  if [ \"$2\" = \"emulator-5554\" ]; then\n"
                    "    printf 'Pixel_CloseTest\\nOK\\n'\n"
                    "  else\n"
                    "    printf 'Pixel_External\\nOK\\n'\n"
                    "  fi\n"
                    "  exit 0\n"
                    "fi\n"
                    "if [ \"$1\" = \"-s\" ] && [ \"$3\" = \"emu\" ] && [ \"$4\" = \"kill\" ]; then\n"
                    "  echo \"adb-emu-kill $2\" >> '%s'\n"
                    "  exit 0\n"
                    "fi\n"
                    "exit 0\n",
                    pid_path, log_path);
            fclose(af);
            (void)chmod(adb_path, 0755);
        }

        /* Mock emulator sleeps 0.5s after SIGTERM to prove mcode_android_destroy does NOT wait. */
        FILE *ef = fopen(emu_path, "wb");
        CHECK(ef != NULL);
        if (ef) {
            fprintf(ef,
                    "#!/bin/sh\n"
                    "if [ \"$1\" = \"-list-avds\" ]; then\n"
                    "  printf 'Pixel_CloseTest\\n'\n"
                    "  exit 0\n"
                    "fi\n"
                    "exec >/dev/null 2>&1\n"
                    "echo \"$$\" > '%s'\n"
                    "trap 'echo emu-term >> \"%s\"; sleep 0.5; echo emu-done >> \"%s\"; exit 0' TERM\n"
                    "while :; do sleep 0.1; done\n",
                    pid_path, log_path, log_path);
            fclose(ef);
            (void)chmod(emu_path, 0755);
        }

        android_test_setenv("MCODE_ANDROID_ADB", adb_path);
        android_test_setenv("MCODE_ANDROID_EMULATOR", emu_path);
        android_test_setenv("MCODE_ANDROID_GRPC_DIR", gdir);

        /* External-only session: destroying manager must NOT kill emulator-5556 */
        mcode_android_mgr *ext_mgr = mcode_android_create();
        CHECK(ext_mgr != NULL);
        if (ext_mgr) {
            mcode_android_set_active(ext_mgr, true);
            mcode_android_refresh(ext_mgr);
            mcode_android_snapshot *snap = (mcode_android_snapshot *)calloc(1, sizeof *snap);
            CHECK(snap != NULL);
            for (int i = 0; i < 120 && snap; ++i) {
                mcode_android_get_snapshot(ext_mgr, snap);
                if (snap->discover_gen > 0 && snap->device_count >= 1) break;
                remote_test_sleep_ms(20);
            }
            CHECK(snap && snap->device_count == 1);
            free(snap);
            mcode_android_destroy(ext_mgr);
            remote_test_sleep_ms(120);
            char log_txt[4096] = "";
            read_small_file(log_path, log_txt, sizeof log_txt);
            CHECK(strstr(log_txt, "emulator-5556") == NULL);
        }

        /* Launched-emulator session: destroy returns immediately & detached helper stops it */
        mcode_android_mgr *mgr = mcode_android_create();
        CHECK(mgr != NULL);
        if (mgr) {
            mcode_android_set_active(mgr, true);
            mcode_android_refresh(mgr);
            mcode_android_snapshot *snap = (mcode_android_snapshot *)calloc(1, sizeof *snap);
            CHECK(snap != NULL);
            for (int i = 0; i < 120 && snap; ++i) {
                mcode_android_get_snapshot(mgr, snap);
                if (snap->discover_gen > 0 && snap->has_emulator) break;
                remote_test_sleep_ms(20);
            }
            CHECK(snap && snap->has_emulator);

            mcode_android_launch_avd(mgr, "Pixel_CloseTest");
            /* Wait until mock emulator starts and discovery matches emulator-5554 */
            bool matched = false;
            for (int i = 0; i < 150 && snap; ++i) {
                mcode_android_get_snapshot(mgr, snap);
                if (!snap->launching && strcmp(snap->selected_serial, "emulator-5554") == 0) {
                    matched = true;
                    break;
                }
                remote_test_sleep_ms(25);
            }
            CHECK(matched);
            free(snap);

            double t0 = mcode_now_mono();
            mcode_android_destroy(mgr);
            double elapsed = mcode_now_mono() - t0;
            CHECK(elapsed < 0.40);

            /* Wait for detached shutdown process to finish killing emulator-5554 */
            bool saw_adb_kill = false, saw_emu_done = false, saw_ext_kill = false;
            for (int i = 0; i < 120; ++i) {
                char log_txt[4096] = "";
                read_small_file(log_path, log_txt, sizeof log_txt);
                if (log_txt[0]) {
                    saw_adb_kill = strstr(log_txt, "adb-emu-kill emulator-5554") != NULL;
                    saw_emu_done = strstr(log_txt, "emu-done") != NULL;
                    saw_ext_kill = strstr(log_txt, "emulator-5556") != NULL;
                    if (saw_adb_kill && saw_emu_done) break;
                }
                remote_test_sleep_ms(30);
            }
            CHECK(saw_adb_kill);
            CHECK(saw_emu_done);
            CHECK(!saw_ext_kill);
        }

        /* 1b. Tab-close helper (mcode_android_stop_emulators):
         *     - stops a still-booting Mcode-launched emulator in the background without error
         *     - ignores physical USB devices when selected
         *     - stops the selected online emulator asynchronously without duplicate emu kill */
        {
            char boot_adb[MCODE_PATH_MAX + 32];
            char boot_emu[MCODE_PATH_MAX + 32];
            char boot_log[MCODE_PATH_MAX + 32];
            char boot_pid[MCODE_PATH_MAX + 32];
            char online_flag[MCODE_PATH_MAX + 32];
            snprintf(boot_adb, sizeof boot_adb, "%s/adb_tabclose", tdir);
            snprintf(boot_emu, sizeof boot_emu, "%s/emu_tabclose", tdir);
            snprintf(boot_log, sizeof boot_log, "%s/tabclose.log", tdir);
            snprintf(boot_pid, sizeof boot_pid, "%s/boot.pid", tdir);
            snprintf(online_flag, sizeof online_flag, "%s/online.flag", tdir);

            FILE *baf = fopen(boot_adb, "wb");
            CHECK(baf != NULL);
            if (baf) {
                fprintf(baf,
                        "#!/bin/sh\n"
                        "if [ \"$1\" = \"devices\" ]; then\n"
                        "  printf 'List of devices attached\\n'\n"
                        "  if [ -f '%s' ]; then\n"
                        "    printf 'R5CR12345\\tdevice model:Pixel_USB\\n'\n"
                        "    printf 'emulator-5554\\tdevice model:TabCloseEmu\\n'\n"
                        "  fi\n"
                        "  exit 0\n"
                        "fi\n"
                        "if [ \"$1\" = \"-s\" ] && [ \"$3\" = \"emu\" ] && [ \"$4\" = \"avd\" ]; then\n"
                        "  printf 'Pixel_BootTest\\nOK\\n'\n"
                        "  exit 0\n"
                        "fi\n"
                        "if [ \"$1\" = \"-s\" ] && [ \"$3\" = \"emu\" ] && [ \"$4\" = \"kill\" ]; then\n"
                        "  echo \"adb-emu-kill $2\" >> '%s'\n"
                        "  exit 0\n"
                        "fi\n"
                        "exit 0\n",
                        online_flag, boot_log);
                fclose(baf);
                (void)chmod(boot_adb, 0755);
            }

            FILE *bef = fopen(boot_emu, "wb");
            CHECK(bef != NULL);
            if (bef) {
                fprintf(bef,
                        "#!/bin/sh\n"
                        "if [ \"$1\" = \"-list-avds\" ]; then\n"
                        "  printf 'Pixel_BootTest\\n'\n"
                        "  exit 0\n"
                        "fi\n"
                        "exec >/dev/null 2>&1\n"
                        "echo \"$$\" > '%s'\n"
                        "trap 'echo boot-emu-term >> \"%s\"; sleep 0.4; echo boot-emu-done >> \"%s\"; exit 0' TERM\n"
                        "while :; do sleep 0.1; done\n",
                        boot_pid, boot_log, boot_log);
                fclose(bef);
                (void)chmod(boot_emu, 0755);
            }

            android_test_setenv("MCODE_ANDROID_ADB", boot_adb);
            android_test_setenv("MCODE_ANDROID_EMULATOR", boot_emu);

            mcode_android_mgr *tmgr = mcode_android_create();
            CHECK(tmgr != NULL);
            if (tmgr) {
                mcode_android_set_active(tmgr, true);
                mcode_android_refresh(tmgr);
                mcode_android_snapshot *snap = (mcode_android_snapshot *)calloc(1, sizeof *snap);
                CHECK(snap != NULL);
                for (int i = 0; i < 120 && snap; ++i) {
                    mcode_android_get_snapshot(tmgr, snap);
                    if (snap->discover_gen > 0 && snap->has_emulator) break;
                    remote_test_sleep_ms(20);
                }
                CHECK(snap && snap->has_emulator && snap->device_count == 0);

                /* Launch AVD while offline (stays in launching state) and stop on tab close */
                mcode_android_launch_avd(tmgr, "Pixel_BootTest");
                bool spawned = false;
                for (int i = 0; i < 100; ++i) {
                    char pbuf[64] = "";
                    read_small_file(boot_pid, pbuf, sizeof pbuf);
                    if (pbuf[0]) { spawned = true; break; }
                    remote_test_sleep_ms(20);
                }
                CHECK(spawned);
                mcode_android_get_snapshot(tmgr, snap);
                CHECK(snap && snap->launching);

                double t0 = mcode_now_mono();
                mcode_android_stop_emulators(tmgr);
                double elapsed = mcode_now_mono() - t0;
                CHECK(elapsed < 0.35);

                mcode_android_get_snapshot(tmgr, snap);
                CHECK(snap && !snap->launching && snap->error[0] == '\0');

                bool saw_boot_done = false;
                for (int i = 0; i < 120; ++i) {
                    char ltxt[4096] = "";
                    read_small_file(boot_log, ltxt, sizeof ltxt);
                    if (strstr(ltxt, "boot-emu-done") != NULL) {
                        saw_boot_done = true;
                        break;
                    }
                    remote_test_sleep_ms(30);
                }
                CHECK(saw_boot_done);

                /* Now expose USB device + online emulator; USB selection must NOT be killed */
                FILE *of = fopen(online_flag, "wb");
                CHECK(of != NULL);
                if (of) { fputs("1\n", of); fclose(of); }
                (void)unlink(boot_log);
                mcode_android_refresh(tmgr);
                for (int i = 0; i < 120 && snap; ++i) {
                    mcode_android_get_snapshot(tmgr, snap);
                    if (snap->device_count == 2) break;
                    remote_test_sleep_ms(20);
                }
                CHECK(snap && snap->device_count == 2);

                mcode_android_select_device(tmgr, "R5CR12345");
                mcode_android_stop_emulators(tmgr);
                mcode_android_get_snapshot(tmgr, snap);
                CHECK(snap && !snap->stopping);
                remote_test_sleep_ms(120);
                {
                    char ltxt[4096] = "";
                    read_small_file(boot_log, ltxt, sizeof ltxt);
                    CHECK(strstr(ltxt, "adb-emu-kill") == NULL);
                }

                /* Selecting the online emulator and calling stop_emulators stops it once */
                mcode_android_select_device(tmgr, "emulator-5554");
                mcode_android_stop_emulators(tmgr);
                mcode_android_stop_emulators(tmgr); /* duplicate call while stopping must be ignored */
                mcode_android_get_snapshot(tmgr, snap);
                CHECK(snap && snap->stopping && strcmp(snap->stopping_serial, "emulator-5554") == 0);

                int kill_hits = 0;
                for (int i = 0; i < 120; ++i) {
                    char ltxt[4096] = "";
                    read_small_file(boot_log, ltxt, sizeof ltxt);
                    kill_hits = 0;
                    const char *p = ltxt;
                    while ((p = strstr(p, "adb-emu-kill emulator-5554")) != NULL) {
                        kill_hits++;
                        p += 26;
                    }
                    if (kill_hits > 0) break;
                    remote_test_sleep_ms(20);
                }
                remote_test_sleep_ms(100);
                {
                    char ltxt[4096] = "";
                    read_small_file(boot_log, ltxt, sizeof ltxt);
                    kill_hits = 0;
                    const char *p = ltxt;
                    while ((p = strstr(p, "adb-emu-kill emulator-5554")) != NULL) {
                        kill_hits++;
                        p += 26;
                    }
                    CHECK(kill_hits == 1);
                    CHECK(strstr(ltxt, "R5CR12345") == NULL);
                }

                /* Removing online_flag clears stopping cleanly even while inactive */
                mcode_android_set_active(tmgr, false);
                (void)unlink(online_flag);
                bool cleared = false;
                for (int i = 0; i < 150 && snap; ++i) {
                    mcode_android_get_snapshot(tmgr, snap);
                    if (!snap->stopping && !snap->connected) { cleared = true; break; }
                    remote_test_sleep_ms(25);
                }
                CHECK(cleared);

                free(snap);
                mcode_android_destroy(tmgr);
            }
        }

        /* 1c. Stalled stop escalation: when graceful gRPC setVmState(SHUTDOWN) + adb emu kill
         *     fail to stop an emulator (e.g. headless macOS sigsuspend bug), Mcode escalates
         *     to adb/SIGTERM fallback and then SIGKILL (launched) or gRPC TERMINATE (external)
         *     instead of timing out after 30s. */
        if (mcode_net_init()) {
            int port_l = 0, port_e = 0;
            mcode_sock lfd_l = mcode_net_listen("127.0.0.1", 0, &port_l, NULL, 0);
            mcode_sock lfd_e = mcode_net_listen("127.0.0.1", 0, &port_e, NULL, 0);
            CHECK(lfd_l != MCODE_SOCK_INVALID && port_l > 0);
            CHECK(lfd_e != MCODE_SOCK_INVALID && port_e > 0);

            if (lfd_l != MCODE_SOCK_INVALID && lfd_e != MCODE_SOCK_INVALID) {
                mock_grpc_srv srv_l, srv_e;
                memset(&srv_l, 0, sizeof srv_l);
                memset(&srv_e, 0, sizeof srv_e);
                srv_l.listen_fd = lfd_l;
                srv_e.listen_fd = lfd_e;
                mcode_mutex_init(&srv_l.mu);
                mcode_mutex_init(&srv_e.mu);
                mcode_thread_handle th_l, th_e;
                bool st_l = mcode_thread_create(&th_l, mock_grpc_accept_loop, &srv_l);
                bool st_e = mcode_thread_create(&th_e, mock_grpc_accept_loop, &srv_e);
                CHECK(st_l && st_e);

                char sgdir[MCODE_PATH_MAX + 32];
                char sadb[MCODE_PATH_MAX + 32];
                char semu[MCODE_PATH_MAX + 32];
                char slog[MCODE_PATH_MAX + 32];
                char spid[MCODE_PATH_MAX + 32];
                char eflag[MCODE_PATH_MAX + 32];
                char ini_l[MCODE_PATH_MAX + 64];
                char ini_e[MCODE_PATH_MAX + 64];
                snprintf(sgdir, sizeof sgdir, "%s/sgrpc", tdir);
                snprintf(sadb, sizeof sadb, "%s/adb_stuck", tdir);
                snprintf(semu, sizeof semu, "%s/emu_stuck", tdir);
                snprintf(slog, sizeof slog, "%s/stuck.log", tdir);
                snprintf(spid, sizeof spid, "%s/stuck.pid", tdir);
                snprintf(eflag, sizeof eflag, "%s/ext.alive", tdir);
                snprintf(ini_l, sizeof ini_l, "%s/pid_111111.ini", sgdir);
                snprintf(ini_e, sizeof ini_e, "%s/pid_222222.ini", sgdir);
                (void)mkdir(sgdir, 0755);

                FILE *fl = fopen(ini_l, "wb");
                if (fl) {
                    fprintf(fl, "port.serial=5554\navd.id=Pixel_Stuck\ngrpc.port=%d\n", port_l);
                    fclose(fl);
                }
                FILE *fe = fopen(ini_e, "wb");
                if (fe) {
                    fprintf(fe, "port.serial=5556\navd.id=Pixel_Ext\ngrpc.port=%d\n", port_e);
                    fclose(fe);
                }
                FILE *ff = fopen(eflag, "wb");
                if (ff) { fputs("1\n", ff); fclose(ff); }

                FILE *saf = fopen(sadb, "wb");
                CHECK(saf != NULL);
                if (saf) {
                    fprintf(saf,
                            "#!/bin/sh\n"
                            "if [ \"$1\" = \"devices\" ]; then\n"
                            "  printf 'List of devices attached\\n'\n"
                            "  if [ -f '%s' ]; then\n"
                            "    p=$(cat '%s' 2>/dev/null)\n"
                            "    if [ -n \"$p\" ] && kill -0 \"$p\" 2>/dev/null; then\n"
                            "      printf 'emulator-5554\\tdevice model:StuckEmu\\n'\n"
                            "    fi\n"
                            "  fi\n"
                            "  if [ -f '%s' ]; then\n"
                            "    printf 'emulator-5556\\tdevice model:ExtStuckEmu\\n'\n"
                            "  fi\n"
                            "  exit 0\n"
                            "fi\n"
                            "if [ \"$1\" = \"-s\" ] && [ \"$3\" = \"emu\" ] && [ \"$4\" = \"avd\" ]; then\n"
                            "  if [ \"$2\" = \"emulator-5554\" ]; then printf 'Pixel_Stuck\\nOK\\n';\n"
                            "  else printf 'Pixel_Ext\\nOK\\n'; fi\n"
                            "  exit 0\n"
                            "fi\n"
                            "if [ \"$1\" = \"-s\" ] && [ \"$3\" = \"emu\" ] && [ \"$4\" = \"kill\" ]; then\n"
                            "  echo \"adb-emu-kill $2\" >> '%s'\n"
                            "  exit 0\n"
                            "fi\n"
                            "exit 0\n",
                            spid, spid, eflag, slog);
                    fclose(saf);
                    (void)chmod(sadb, 0755);
                }

                FILE *sef = fopen(semu, "wb");
                CHECK(sef != NULL);
                if (sef) {
                    fprintf(sef,
                            "#!/bin/sh\n"
                            "if [ \"$1\" = \"-list-avds\" ]; then\n"
                            "  printf 'Pixel_Stuck\\n'\n"
                            "  exit 0\n"
                            "fi\n"
                            "exec >/dev/null 2>&1\n"
                            "echo \"$$\" > '%s'\n"
                            "trap 'echo stuck-term >> \"%s\"' TERM\n"
                            "while :; do sleep 0.1; done\n",
                            spid, slog);
                    fclose(sef);
                    (void)chmod(semu, 0755);
                }

                android_test_setenv("MCODE_ANDROID_ADB", sadb);
                android_test_setenv("MCODE_ANDROID_EMULATOR", semu);
                android_test_setenv("MCODE_ANDROID_GRPC_DIR", sgdir);

                mcode_android_mgr *mgr_l = mcode_android_create();
                mcode_android_mgr *mgr_e = mcode_android_create();
                mcode_android_snapshot *snap_l = (mcode_android_snapshot *)calloc(1, sizeof *snap_l);
                mcode_android_snapshot *snap_e = (mcode_android_snapshot *)calloc(1, sizeof *snap_e);
                CHECK(mgr_l != NULL && mgr_e != NULL && snap_l != NULL && snap_e != NULL);

                if (mgr_l && mgr_e && snap_l && snap_e) {
                    mcode_android_set_active(mgr_l, true);
                    mcode_android_set_active(mgr_e, true);
                    mcode_android_refresh(mgr_l);
                    mcode_android_refresh(mgr_e);
                    for (int i = 0; i < 120; ++i) {
                        mcode_android_get_snapshot(mgr_l, snap_l);
                        mcode_android_get_snapshot(mgr_e, snap_e);
                        if (snap_l->discover_gen > 0 && snap_l->has_emulator &&
                            snap_e->discover_gen > 0 && snap_e->connected &&
                            snap_e->frame_gen > 0 &&
                            strcmp(snap_e->selected_serial, "emulator-5556") == 0) {
                            break;
                        }
                        remote_test_sleep_ms(25);
                    }
                    CHECK(snap_l->has_emulator);
                    CHECK(snap_e->connected && strcmp(snap_e->selected_serial, "emulator-5556") == 0);

                    mcode_android_launch_avd(mgr_l, "Pixel_Stuck");
                    bool launched_ready = false;
                    for (int i = 0; i < 160; ++i) {
                        mcode_android_get_snapshot(mgr_l, snap_l);
                        if (!snap_l->launching && snap_l->connected &&
                            strcmp(snap_l->selected_serial, "emulator-5554") == 0 &&
                            snap_l->frame_gen > 0) {
                            launched_ready = true;
                            break;
                        }
                        remote_test_sleep_ms(25);
                    }
                    CHECK(launched_ready);

                    /* Trigger stop on both stalled emulators in parallel */
                    mcode_android_stop_emulator(mgr_l, "emulator-5554");
                    mcode_android_stop_emulator(mgr_e, "emulator-5556");

                    bool both_cleared = false;
                    bool ext_removed = false;
                    for (int i = 0; i < 640; ++i) {
                        if (!ext_removed) {
                            mcode_mutex_lock(&srv_e.mu);
                            bool term = srv_e.saw_terminate;
                            mcode_mutex_unlock(&srv_e.mu);
                            if (term) {
                                (void)unlink(eflag);
                                ext_removed = true;
                            }
                        }
                        mcode_android_get_snapshot(mgr_l, snap_l);
                        mcode_android_get_snapshot(mgr_e, snap_e);
                        if (!snap_l->stopping && !snap_e->stopping && ext_removed) {
                            both_cleared = true;
                            break;
                        }
                        remote_test_sleep_ms(25);
                    }
                    CHECK(both_cleared);
                    CHECK_STR(snap_l->error, "");
                    CHECK_STR(snap_e->error, "");

                    mcode_mutex_lock(&srv_l.mu);
                    CHECK(srv_l.saw_shutdown);
                    mcode_mutex_unlock(&srv_l.mu);
                    mcode_mutex_lock(&srv_e.mu);
                    CHECK(srv_e.saw_shutdown);
                    CHECK(srv_e.saw_terminate);
                    mcode_mutex_unlock(&srv_e.mu);

                    char ltxt[4096] = "";
                    read_small_file(slog, ltxt, sizeof ltxt);
                    CHECK(strstr(ltxt, "adb-emu-kill emulator-5554") != NULL);
                    CHECK(strstr(ltxt, "adb-emu-kill emulator-5556") != NULL);
                    CHECK(strstr(ltxt, "stuck-term") != NULL);

                    char pbuf[64] = "";
                    read_small_file(spid, pbuf, sizeof pbuf);
                    long sp = strtol(pbuf, NULL, 10);
                    CHECK(sp > 0);
                    if (sp > 0) {
                        bool dead = false;
                        for (int i = 0; i < 40; ++i) {
                            if (kill((pid_t)sp, 0) != 0) { dead = true; break; }
                            remote_test_sleep_ms(25);
                        }
                        CHECK(dead);
                        if (!dead) kill((pid_t)sp, SIGKILL);
                    }
                }

                free(snap_l);
                free(snap_e);
                mcode_android_destroy(mgr_l);
                mcode_android_destroy(mgr_e);

                mcode_mutex_lock(&srv_l.mu); srv_l.stop = true; mcode_mutex_unlock(&srv_l.mu);
                mcode_mutex_lock(&srv_e.mu); srv_e.stop = true; mcode_mutex_unlock(&srv_e.mu);
                mcode_net_shutdown(lfd_l); mcode_net_close(lfd_l);
                mcode_net_shutdown(lfd_e); mcode_net_close(lfd_e);
                if (st_l) mcode_thread_join(th_l);
                if (st_e) mcode_thread_join(th_e);
                remote_test_sleep_ms(30);
                mcode_mutex_destroy(&srv_l.mu);
                mcode_mutex_destroy(&srv_e.mu);
            } else {
                if (lfd_l != MCODE_SOCK_INVALID) mcode_net_close(lfd_l);
                if (lfd_e != MCODE_SOCK_INVALID) mcode_net_close(lfd_e);
            }
        }

        android_test_setenv("MCODE_ANDROID_ADB", old_adb[0] ? old_adb : NULL);
        android_test_setenv("MCODE_ANDROID_EMULATOR", old_emu[0] ? old_emu : NULL);
        android_test_setenv("MCODE_ANDROID_GRPC_DIR", old_gdir[0] ? old_gdir : NULL);
    }

    /* 2. iOS Simulator: detached shutdown closes only simulators Mcode booted, without blocking,
     *    and cancels an in-flight slow boot immediately on destroy. */
    {
        char old_xcrun[1024] = "";
        const char *ex = getenv("MCODE_IOS_XCRUN_BIN");
        if (ex) snprintf(old_xcrun, sizeof old_xcrun, "%s", ex);

        char tdir[MCODE_PATH_MAX];
        make_temp_dir(tdir, sizeof tdir, "iosshut");
        char xcrun_path[MCODE_PATH_MAX + 32];
        char log_path[MCODE_PATH_MAX + 32];
        char state_path[MCODE_PATH_MAX + 32];
        snprintf(xcrun_path, sizeof xcrun_path, "%s/xcrun", tdir);
        snprintf(log_path, sizeof log_path, "%s/log.txt", tdir);
        snprintf(state_path, sizeof state_path, "%s/booted.flag", tdir);

        FILE *xf = fopen(xcrun_path, "wb");
        CHECK(xf != NULL);
        if (xf) {
            fprintf(xf,
                    "#!/bin/sh\n"
                    "if [ \"$1\" = \"--find\" ] && [ \"$2\" = \"simctl\" ]; then\n"
                    "  echo '/mock/simctl'\n"
                    "  exit 0\n"
                    "fi\n"
                    "if [ \"$1\" = \"simctl\" ] && [ \"$2\" = \"list\" ]; then\n"
                    "  st='Shutdown'\n"
                    "  [ -f '%s' ] && st='Booted'\n"
                    "  printf '{\"devices\":{\"com.apple.CoreSimulator.SimRuntime.iOS-18-2\":["
                    "{\"udid\":\"AAAAAAAA-AAAA-AAAA-AAAA-AAAAAAAAAAAA\",\"name\":\"iPhone Ext\",\"state\":\"Booted\",\"isAvailable\":true},"
                    "{\"udid\":\"BBBBBBBB-BBBB-BBBB-BBBB-BBBBBBBBBBBB\",\"name\":\"iPhone Opened\",\"state\":\"%%s\",\"isAvailable\":true},"
                    "{\"udid\":\"CCCCCCCC-CCCC-CCCC-CCCC-CCCCCCCCCCCC\",\"name\":\"iPhone Slow\",\"state\":\"Shutdown\",\"isAvailable\":true}"
                    "]}}\\n' \"$st\"\n"
                    "  exit 0\n"
                    "fi\n"
                    "if [ \"$1\" = \"simctl\" ] && [ \"$2\" = \"boot\" ]; then\n"
                    "  echo \"boot $3\" >> '%s'\n"
                    "  if [ \"$3\" = \"CCCCCCCC-CCCC-CCCC-CCCC-CCCCCCCCCCCC\" ]; then\n"
                    "    sleep 10\n"
                    "    exit 0\n"
                    "  fi\n"
                    "  touch '%s'\n"
                    "  exit 0\n"
                    "fi\n"
                    "if [ \"$1\" = \"simctl\" ] && [ \"$2\" = \"shutdown\" ]; then\n"
                    "  sleep 0.45\n"
                    "  rm -f '%s'\n"
                    "  echo \"shutdown $3\" >> '%s'\n"
                    "  exit 0\n"
                    "fi\n"
                    "exit 0\n",
                    state_path, log_path, state_path, state_path, log_path);
            fclose(xf);
            (void)chmod(xcrun_path, 0755);
        }

        android_test_setenv("MCODE_IOS_XCRUN_BIN", xcrun_path);

        /* 2a. Boot simulator BBBB, then destroy -> instant exit & detached shutdown of BBBB only */
        mcode_ios_mgr *imgr = mcode_ios_create();
        CHECK(imgr != NULL);
        if (imgr) {
            mcode_ios_set_active(imgr, true);
            mcode_ios_refresh(imgr);
            mcode_ios_snapshot *isnap = (mcode_ios_snapshot *)calloc(1, sizeof *isnap);
            CHECK(isnap != NULL);
            for (int i = 0; i < 120 && isnap; ++i) {
                mcode_ios_get_snapshot(imgr, isnap);
                if (isnap->discover_gen > 0 && isnap->device_count == 3) break;
                remote_test_sleep_ms(20);
            }
            CHECK(isnap && isnap->device_count == 3);

            CHECK(mcode_ios_boot_device(imgr, "BBBBBBBB-BBBB-BBBB-BBBB-BBBBBBBBBBBB"));
            bool booted = false;
            for (int i = 0; i < 120 && isnap; ++i) {
                mcode_ios_get_snapshot(imgr, isnap);
                if (isnap->connected &&
                    strcmp(isnap->selected_udid, "BBBBBBBB-BBBB-BBBB-BBBB-BBBBBBBBBBBB") == 0) {
                    booted = true;
                    break;
                }
                remote_test_sleep_ms(20);
            }
            CHECK(booted);
            free(isnap);

            double t0 = mcode_now_mono();
            mcode_ios_destroy(imgr);
            double elapsed = mcode_now_mono() - t0;
            /* shutdown mock sleeps 0.45s, so returning < 0.35s proves non-blocking detached close */
            CHECK(elapsed < 0.35);

            bool saw_shut_b = false, saw_shut_a = false;
            for (int i = 0; i < 100; ++i) {
                char log_txt[4096] = "";
                read_small_file(log_path, log_txt, sizeof log_txt);
                if (log_txt[0]) {
                    saw_shut_b = strstr(log_txt, "shutdown BBBBBBBB-BBBB-BBBB-BBBB-BBBBBBBBBBBB") != NULL;
                    saw_shut_a = strstr(log_txt, "shutdown AAAAAAAA-AAAA-AAAA-AAAA-AAAAAAAAAAAA") != NULL;
                    if (saw_shut_b) break;
                }
                remote_test_sleep_ms(30);
            }
            CHECK(saw_shut_b);
            CHECK(!saw_shut_a);
        }

        /* 2b. Slow in-flight simctl boot (10s) is cancelled immediately and still triggers detached shutdown */
        (void)unlink(log_path);
        mcode_ios_mgr *imgr2 = mcode_ios_create();
        CHECK(imgr2 != NULL);
        if (imgr2) {
            mcode_ios_set_active(imgr2, true);
            mcode_ios_refresh(imgr2);
            mcode_ios_snapshot *isnap = (mcode_ios_snapshot *)calloc(1, sizeof *isnap);
            for (int i = 0; i < 120 && isnap; ++i) {
                mcode_ios_get_snapshot(imgr2, isnap);
                if (isnap->discover_gen > 0 && isnap->has_simctl) break;
                remote_test_sleep_ms(20);
            }
            free(isnap);

            CHECK(mcode_ios_boot_device(imgr2, "CCCCCCCC-CCCC-CCCC-CCCC-CCCCCCCCCCCC"));
            /* Wait until mock xcrun has actually started the slow boot */
            bool started = false;
            for (int i = 0; i < 100; ++i) {
                char log_txt[4096] = "";
                read_small_file(log_path, log_txt, sizeof log_txt);
                if (log_txt[0]) {
                    started = strstr(log_txt, "boot CCCCCCCC-CCCC-CCCC-CCCC-CCCCCCCCCCCC") != NULL;
                    if (started) break;
                }
                remote_test_sleep_ms(20);
            }
            CHECK(started);

            double t0 = mcode_now_mono();
            mcode_ios_destroy(imgr2);
            double elapsed = mcode_now_mono() - t0;
            CHECK(elapsed < 0.35);

            bool saw_shut_c = false;
            for (int i = 0; i < 100; ++i) {
                char log_txt[4096] = "";
                read_small_file(log_path, log_txt, sizeof log_txt);
                if (log_txt[0]) {
                    saw_shut_c = strstr(log_txt, "shutdown CCCCCCCC-CCCC-CCCC-CCCC-CCCCCCCCCCCC") != NULL;
                    if (saw_shut_c) break;
                }
                remote_test_sleep_ms(30);
            }
            CHECK(saw_shut_c);
        }

        /* 2c. Tab-close helper (mcode_ios_stop_simulators):
         *     - shuts down booted simulator asynchronously without blocking or duplicates,
         *       and clears stopping/connected even while inactive
         *     - cancels a slow in-flight simctl boot immediately without error status and shuts it down
         *     - is a no-op when all simulators are already shut down */
        (void)unlink(log_path);
        (void)unlink(state_path);
        mcode_ios_mgr *imgr3 = mcode_ios_create();
        CHECK(imgr3 != NULL);
        if (imgr3) {
            mcode_ios_set_active(imgr3, true);
            mcode_ios_refresh(imgr3);
            mcode_ios_snapshot *isnap = (mcode_ios_snapshot *)calloc(1, sizeof *isnap);
            CHECK(isnap != NULL);
            for (int i = 0; i < 120 && isnap; ++i) {
                mcode_ios_get_snapshot(imgr3, isnap);
                if (isnap->discover_gen > 0 && isnap->device_count == 3) break;
                remote_test_sleep_ms(20);
            }
            CHECK(isnap && isnap->device_count == 3);

            CHECK(mcode_ios_boot_device(imgr3, "BBBBBBBB-BBBB-BBBB-BBBB-BBBBBBBBBBBB"));
            bool booted = false;
            for (int i = 0; i < 120 && isnap; ++i) {
                mcode_ios_get_snapshot(imgr3, isnap);
                if (isnap->connected &&
                    strcmp(isnap->selected_udid, "BBBBBBBB-BBBB-BBBB-BBBB-BBBBBBBBBBBB") == 0) {
                    booted = true;
                    break;
                }
                remote_test_sleep_ms(20);
            }
            CHECK(booted);

            /* Closing tab while booted: non-blocking, deduplicated, refreshes while inactive */
            (void)unlink(log_path);
            mcode_ios_set_active(imgr3, false);
            double t0 = mcode_now_mono();
            mcode_ios_stop_simulators(imgr3);
            mcode_ios_stop_simulators(imgr3); /* duplicate must be ignored */
            double elapsed = mcode_now_mono() - t0;
            CHECK(elapsed < 0.35);

            mcode_ios_get_snapshot(imgr3, isnap);
            CHECK(isnap && isnap->stopping &&
                  strcmp(isnap->stopping_udid, "BBBBBBBB-BBBB-BBBB-BBBB-BBBBBBBBBBBB") == 0);

            bool stopped_b = false;
            for (int i = 0; i < 150 && isnap; ++i) {
                mcode_ios_get_snapshot(imgr3, isnap);
                if (!isnap->stopping) {
                    for (int di = 0; di < isnap->device_count; ++di) {
                        if (strcmp(isnap->devices[di].udid,
                                   "BBBBBBBB-BBBB-BBBB-BBBB-BBBBBBBBBBBB") == 0 &&
                            isnap->devices[di].state == MCODE_IOS_DEV_SHUTDOWN) {
                            stopped_b = true;
                            break;
                        }
                    }
                    if (stopped_b) break;
                }
                remote_test_sleep_ms(25);
            }
            CHECK(stopped_b);
            {
                char log_txt[4096] = "";
                read_small_file(log_path, log_txt, sizeof log_txt);
                int hits_b = 0;
                const char *p = log_txt;
                while ((p = strstr(p, "shutdown BBBBBBBB-BBBB-BBBB-BBBB-BBBBBBBBBBBB")) != NULL) {
                    hits_b++;
                    p += 45;
                }
                CHECK(hits_b == 1);
                CHECK(strstr(log_txt, "shutdown AAAAAAAA-AAAA-AAAA-AAAA-AAAAAAAAAAAA") == NULL);
            }

            /* Closing tab while slow 10s boot is in flight: cancels immediately & shuts down cleanly */
            (void)unlink(log_path);
            mcode_ios_get_snapshot(imgr3, isnap);
            uint64_t seq_before = isnap ? isnap->status_seq : 0;
            CHECK(mcode_ios_boot_device(imgr3, "CCCCCCCC-CCCC-CCCC-CCCC-CCCCCCCCCCCC"));
            bool boot_started = false;
            for (int i = 0; i < 100; ++i) {
                char log_txt[4096] = "";
                read_small_file(log_path, log_txt, sizeof log_txt);
                if (strstr(log_txt, "boot CCCCCCCC-CCCC-CCCC-CCCC-CCCCCCCCCCCC") != NULL) {
                    boot_started = true;
                    break;
                }
                remote_test_sleep_ms(20);
            }
            CHECK(boot_started);

            t0 = mcode_now_mono();
            mcode_ios_stop_simulators(imgr3);
            elapsed = mcode_now_mono() - t0;
            CHECK(elapsed < 0.35);

            mcode_ios_get_snapshot(imgr3, isnap);
            CHECK(isnap && !isnap->booting && isnap->stopping &&
                  strcmp(isnap->stopping_udid, "CCCCCCCC-CCCC-CCCC-CCCC-CCCCCCCCCCCC") == 0);

            bool stopped_c = false;
            for (int i = 0; i < 150 && isnap; ++i) {
                mcode_ios_get_snapshot(imgr3, isnap);
                if (!isnap->stopping) {
                    char log_txt[4096] = "";
                    read_small_file(log_path, log_txt, sizeof log_txt);
                    if (strstr(log_txt, "shutdown CCCCCCCC-CCCC-CCCC-CCCC-CCCCCCCCCCCC") != NULL) {
                        stopped_c = true;
                        break;
                    }
                }
                remote_test_sleep_ms(25);
            }
            CHECK(stopped_c);
            /* Cancelled boot must not emit a spurious error status */
            CHECK(isnap && (isnap->status_seq == seq_before || isnap->status_ok));

            /* Calling stop_simulators when selected simulator is already Shutdown is a no-op */
            mcode_ios_select_device(imgr3, "CCCCCCCC-CCCC-CCCC-CCCC-CCCCCCCCCCCC");
            mcode_ios_stop_simulators(imgr3);
            mcode_ios_get_snapshot(imgr3, isnap);
            CHECK(isnap && !isnap->stopping);

            free(isnap);
            mcode_ios_destroy(imgr3);
        }

        android_test_setenv("MCODE_IOS_XCRUN_BIN", old_xcrun[0] ? old_xcrun : NULL);
    }
#endif
}

static void test_async_agent_launch_checkpoint_steer_stop(void) {
#ifndef _WIN32
    char repo[MCODE_PATH_MAX], err[256] = "";
    make_temp_dir(repo, sizeof repo, "async-launch");
    if (!mcode_git_init_repo(repo, err, sizeof err)) return;

    int rc = 0;
    const char *cfg_name[] = { "git", "config", "user.name", "Mcode Test", NULL };
    const char *cfg_mail[] = { "git", "config", "user.email", "test@mcode.local", NULL };
    const char *cfg_crlf[] = { "git", "config", "core.autocrlf", "false", NULL };
    (void)mcode_proc_run_capture(cfg_name, repo, true, &rc, NULL, NULL);
    (void)mcode_proc_run_capture(cfg_mail, repo, true, &rc, NULL, NULL);
    (void)mcode_proc_run_capture(cfg_crlf, repo, true, &rc, NULL, NULL);
    CHECK(mcode_file_write(repo, "note.txt", "before\n", 7, err, sizeof err));
    CHECK(mcode_git_commit_all(repo, "init", err, sizeof err));
    CHECK(mcode_file_write(repo, "note.txt", "dirty-before\n", 13, err, sizeof err));

    char bin[MCODE_PATH_MAX], log_file[MCODE_PATH_MAX];
    snprintf(bin, sizeof bin, "%s/mock_claude_async.sh", repo);
    snprintf(log_file, sizeof log_file, "%s/stdin.log", repo);
    FILE *bf = fopen(bin, "wb");
    CHECK(bf != NULL);
    if (bf) {
        fprintf(bf,
                "#!/bin/sh\n"
                "printf 'mutated-by-agent\\n' > '%s/note.txt'\n"
                "cnt=0\n"
                "while IFS= read -r line; do\n"
                "  printf '%%s\\n' \"$line\" >> '%s'\n"
                "  cnt=$((cnt + 1))\n"
                "  if [ \"$cnt\" -eq 1 ]; then\n"
                "    printf '{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"sess_async_1\"}\\n'\n"
                "    printf '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"first reply\"}]}}\\n'\n"
                "  fi\n"
                "  if [ \"$cnt\" -ge 2 ]; then\n"
                "    printf '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"steered reply\"}]}}\\n'\n"
                "    printf '{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false}\\n'\n"
                "    break\n"
                "  fi\n"
                "done\n",
                repo, log_file);
        fclose(bf);
    }
    CHECK(chmod(bin, 0755) == 0);

    app_settings st;
    memset(&st, 0, sizeof st);
    snprintf(st.mcode.claude_bin, sizeof st.mcode.claude_bin, "%s", bin);

    mcode_thread t;
    memset(&t, 0, sizeof t);
    snprintf(t.id, sizeof t.id, "thr_async_1");
    snprintf(t.workdir, sizeof t.workdir, "%s", repo);
    t.agent = APP_AGENT_CLAUDE;
    t.perm_mode = MCODE_PERM_FULL_ACCESS;

    /* 1. Async launch returns immediately with running turn; mid-launch steer buffers in FIFO order
     *    and checkpoint captures the pre-mutation working tree before the agent runs. */
    mcode_agent_run *run = mcode_agent_start_async(&t, &st, NULL, NULL,
                                                   "Initial prompt", NULL, 0, true,
                                                   err, sizeof err);
    CHECK(run != NULL);
    CHECK(t.active_run == run);
    CHECK(t.turn_count == 1 && t.turns[0].running);
    if (run) {
        mcode_steer_result sres = mcode_agent_steer(run, &t, NULL, "Mid-launch steer", NULL, 0);
        CHECK(sres == MCODE_STEER_INJECTED);
        poll_agent_run_to_completion(run, &t);
        t.active_run = NULL;
    }
    CHECK(t.turn_count == 1 && !t.turns[0].running && !t.turns[0].failed);
    CHECK(strlen(t.turns[0].checkpoint_tree) >= 40);

    char stdin_logged[8192];
    read_small_file(log_file, stdin_logged, sizeof stdin_logged);
    {
        const char *p1 = strstr(stdin_logged, "Initial prompt");
        const char *p2 = strstr(stdin_logged, "Mid-launch steer");
        CHECK(p1 != NULL && p2 != NULL && p1 < p2);
    }

    /* Agent mutated note.txt; restoring the async checkpoint must recover pre-mutation content. */
    check_file_eq(repo, "note.txt", "mutated-by-agent\n");
    CHECK(mcode_git_restore_tree(repo, t.turns[0].checkpoint_tree, err, sizeof err));
    check_file_eq(repo, "note.txt", "dirty-before\n");

    /* 2. Stopping an async run immediately during launch finishes cleanly without hanging. */
    mcode_agent_run *run2 = mcode_agent_start_async(&t, &st, NULL, NULL,
                                                    "Cancel during launch", NULL, 0, true,
                                                    err, sizeof err);
    CHECK(run2 != NULL);
    if (run2) {
        mcode_agent_stop(run2);
        poll_agent_run_to_completion(run2, &t);
        t.active_run = NULL;
    }
    CHECK(t.turn_count == 2 && !t.turns[1].running);
    mcode_thread_free(&t);
#endif
}

static void test_git_add_to_gitignore(void) {
    char tmp[MCODE_PATH_MAX], repo[MCODE_PATH_MAX], plain[MCODE_PATH_MAX], sub[MCODE_PATH_MAX];
    char err[256] = "";
    make_temp_dir(tmp, sizeof tmp, "gitignore-test");
    snprintf(repo, sizeof repo, "%s/repo", tmp);
    snprintf(plain, sizeof plain, "%s/plain", tmp);
    snprintf(sub, sizeof sub, "%s/sub", repo);
    CHECK(mcode_mkdir_p(repo));
    CHECK(mcode_mkdir_p(plain));
    CHECK(mcode_git_init_repo(repo, err, sizeof err));

    const char *cfg_n[] = { "git", "config", "user.name", "Tester", NULL };
    const char *cfg_e[] = { "git", "config", "user.email", "t@example.com", NULL };
    CHECK(run_git_cmd(repo, cfg_n));
    CHECK(run_git_cmd(repo, cfg_e));

    /* 1. Untracked file creates .gitignore, removes it from Changes, and keeps it on disk */
    CHECK(mcode_file_write(repo, "untracked.log", "hello\n", 6, err, sizeof err));
    CHECK(mcode_git_add_to_gitignore(repo, "untracked.log", err, sizeof err));
    check_file_eq(repo, "untracked.log", "hello\n");
    check_file_eq(repo, ".gitignore", "/untracked.log\n");

    mcode_diff_file *files = NULL;
    int count = 0;
    CHECK(mcode_git_list_changes(repo, &files, &count, NULL, NULL));
    CHECK(count == 1 && files && strcmp(files[0].path, ".gitignore") == 0);
    free(files);
    files = NULL;

    /* 2. Tracked committed file (including MM staged+unstaged changes) is removed from Git cache
     *    without touching the working-tree file, and handles missing trailing newline in .gitignore */
    CHECK(mcode_file_write(repo, "tracked.cfg", "v1\n", 3, err, sizeof err));
    CHECK(mcode_file_write(repo, "foo1.txt", "keep\n", 5, err, sizeof err));
    CHECK(mcode_file_write(repo, "foo[1].txt", "glob-name\n", 10, err, sizeof err));
    CHECK(mcode_file_write(repo, "#hash.txt", "hash-name\n", 10, err, sizeof err));
    CHECK(mcode_file_write(repo, "sub/local.env", "k=1\n", 4, err, sizeof err));
    CHECK(mcode_git_commit_all(repo, "initial", err, sizeof err));

    CHECK(mcode_file_write(repo, ".gitignore", "/untracked.log", 14, err, sizeof err)); /* no trailing LF */
    CHECK(mcode_file_write(repo, "tracked.cfg", "v2\n", 3, err, sizeof err));
    CHECK(mcode_git_stage_file(repo, "tracked.cfg", err, sizeof err));
    CHECK(mcode_file_write(repo, "tracked.cfg", "v3\n", 3, err, sizeof err)); /* MM state */
    CHECK(mcode_git_add_to_gitignore(repo, "tracked.cfg", err, sizeof err));

    check_file_eq(repo, "tracked.cfg", "v3\n");
    check_file_eq(repo, ".gitignore", "/untracked.log\n/tracked.cfg\n");
    CHECK(mcode_git_list_changes(repo, &files, &count, NULL, NULL));
    bool saw_staged_del = false, saw_unstaged_tracked = false;
    for (int i = 0; i < count; ++i) {
        if (strcmp(files[i].path, "tracked.cfg") == 0) {
            if (files[i].staged && strcmp(files[i].status, "D") == 0) saw_staged_del = true;
            if (!files[i].staged) saw_unstaged_tracked = true;
        }
    }
    CHECK(saw_staged_del && !saw_unstaged_tracked);
    free(files);
    files = NULL;

    /* 3. Newly staged file (never committed) disappears completely from Changes and stays on disk */
    CHECK(mcode_file_write(repo, "staged_only.tmp", "temp\n", 5, err, sizeof err));
    CHECK(mcode_git_stage_file(repo, "staged_only.tmp", err, sizeof err));
    CHECK(mcode_file_write(repo, "staged_only.tmp", "temp2\n", 6, err, sizeof err)); /* AM state */
    CHECK(mcode_git_add_to_gitignore(repo, "staged_only.tmp", err, sizeof err));
    check_file_eq(repo, "staged_only.tmp", "temp2\n");
    CHECK(mcode_git_list_changes(repo, &files, &count, NULL, NULL));
    bool saw_staged_only = false;
    for (int i = 0; i < count; ++i) {
        if (strcmp(files[i].path, "staged_only.tmp") == 0) saw_staged_only = true;
    }
    CHECK(!saw_staged_only);
    free(files);
    files = NULL;

    /* 4. Duplicate protection: repeated calls and unanchored matches do not duplicate lines;
     *    re-appends when an earlier rule was negated with '!' */
    CHECK(mcode_git_add_to_gitignore(repo, "tracked.cfg", err, sizeof err));
    check_file_eq(repo, ".gitignore", "/untracked.log\n/tracked.cfg\n/staged_only.tmp\n");

    CHECK(mcode_file_write(repo, ".gitignore", "existing.log\n/neg.log\n!/neg.log\n", 32, err, sizeof err));
    CHECK(mcode_file_write(repo, "existing.log", "x\n", 2, err, sizeof err));
    CHECK(mcode_file_write(repo, "neg.log", "y\n", 2, err, sizeof err));
    CHECK(mcode_git_add_to_gitignore(repo, "existing.log", err, sizeof err));
    check_file_eq(repo, ".gitignore", "existing.log\n/neg.log\n!/neg.log\n");
    CHECK(mcode_git_add_to_gitignore(repo, "neg.log", err, sizeof err));
    check_file_eq(repo, ".gitignore", "existing.log\n/neg.log\n!/neg.log\n/neg.log\n");

    /* 5. Literal pathspec & glob/comment escaping: foo[1].txt ignores & untracks only foo[1].txt, not foo1.txt */
    CHECK(mcode_git_add_to_gitignore(repo, "foo[1].txt", err, sizeof err));
    CHECK(mcode_git_add_to_gitignore(repo, "#hash.txt", err, sizeof err));
    check_file_eq(repo, "foo[1].txt", "glob-name\n");
    check_file_eq(repo, "foo1.txt", "keep\n");
    {
        const char *ls_keep[] = { "git", "--literal-pathspecs", "ls-files", "--error-unmatch", "--", "foo1.txt", NULL };
        const char *ls_drop[] = { "git", "--literal-pathspecs", "ls-files", "--error-unmatch", "--", "foo[1].txt", NULL };
        const char *ls_hash[] = { "git", "--literal-pathspecs", "ls-files", "--error-unmatch", "--", "#hash.txt", NULL };
        const char *ci_glob[] = { "git", "check-ignore", "-q", "--no-index", "--", "foo[1].txt", NULL };
        const char *ci_keep[] = { "git", "check-ignore", "-q", "--no-index", "--", "foo1.txt", NULL };
        const char *ci_hash[] = { "git", "check-ignore", "-q", "--no-index", "--", "#hash.txt", NULL };
        CHECK(run_git_cmd(repo, ls_keep));
        CHECK(!run_git_cmd(repo, ls_drop));
        CHECK(!run_git_cmd(repo, ls_hash));
        CHECK(run_git_cmd(repo, ci_glob));
        CHECK(!run_git_cmd(repo, ci_keep));
        CHECK(run_git_cmd(repo, ci_hash));
    }

    /* 6. Monorepo subdirectory workdir with repo-root-relative path & CRLF preservation */
    CHECK(mcode_file_write(repo, ".gitignore", "existing.log\r\n", 14, err, sizeof err));
    CHECK(mcode_git_add_to_gitignore(sub, "sub/local.env", err, sizeof err));
    check_file_eq(repo, ".gitignore", "existing.log\r\n/sub/local.env\r\n");
    check_file_eq(repo, "sub/local.env", "k=1\n");
    {
        const char *ls_sub[] = { "git", "ls-files", "--error-unmatch", "--", "sub/local.env", NULL };
        const char *ci_sub[] = { "git", "check-ignore", "-q", "--", "sub/local.env", NULL };
        CHECK(!run_git_cmd(repo, ls_sub));
        CHECK(run_git_cmd(repo, ci_sub));
    }

    /* 7. Reject .gitignore itself, traversal, newline injection, .git internals, and non-git folders */
    CHECK(!mcode_git_add_to_gitignore(repo, ".gitignore", err, sizeof err));
    CHECK(err[0] != '\0');
    CHECK(!mcode_git_add_to_gitignore(repo, "../escape.txt", err, sizeof err));
    CHECK(!mcode_git_add_to_gitignore(repo, "bad\nline.txt", err, sizeof err));
    CHECK(!mcode_git_add_to_gitignore(repo, ".git/config", err, sizeof err));
    CHECK(!mcode_git_add_to_gitignore(plain, "any.txt", err, sizeof err));
}

int main(void) {
    test_git_add_to_gitignore();
    test_async_agent_launch_checkpoint_steer_stop();
    test_pr_desc_context_and_parser();
    test_android_logcat_crash_extraction();
    test_prompt_snippets_store_and_slug();
    test_ios_simulator_helpers();
    test_emulator_and_ios_detached_shutdown();
    test_android_grpc();
    test_android_emulator();
    test_serve_auto_update_cli_and_schedule();
    test_remote_update_all_workers();
    test_remote_crypto_and_net();
    test_remote_relay_serve_and_client();
    test_remote_workspace_git_and_files();
    test_remote_terminal();
    test_remote_images();
    test_remote_prompt_images();
    test_remote_queue_and_steer();
    test_remote_network_drop_and_auto_reconnect();
    test_agent_parsers();
    test_text_gen_resolution_and_dispatch();
    test_fast_commit_msg_and_warm_pool();
    test_prior_context_after_fork_and_rewind();
    test_mcp_config_translation();
    test_claude_models_and_usage_parsers();
    test_native_fork_rewind_store_and_migration();
#ifndef _WIN32
    test_live_claude_codex_agy_session_flows();
#endif
    test_cli_updates_helpers();
    test_store_sqlite();
    test_utf8_and_save_poison_pill();
    test_store_multi_instance_races_and_dup_positions();
    test_store_concurrent_project_save();
    test_store_pagination_lazy_fts_and_usage();
    test_files_crud_and_search();
    test_search_replace_large_files_and_fs_watch();
    test_provider_commands();
    test_git_workflows();
    test_git_sync_op_messages();
    test_github_helpers();
    test_default_projects_dir();
    test_proc_kill_and_capture();
    test_external_editor_and_detached_launch();
    test_image_cache_eviction();
    test_image_attachments_and_store();
    test_audit_bugfix_regressions();

    if (g_failures > 0) {
        fprintf(stderr, "mcode_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("mcode_tests: all passed\n");
    return 0;
}
