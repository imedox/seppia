#include "serve/http.h"

#include "core/log.h"
#include "core/os.h"
#include "core/parse.h"
#include "serve/admin_ui.h"
#include "serve/auth.h"
#include "serve/i18n.h"
#include "serve/openapi.h"
#include "serve/protocol.h"
#include "serve/reactor.h"
#include "serve/telemetry.h"
#include "serve/trace.h"
#include "serve/web_ui.h"
#include "tools/desktop_input.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace seppia::serve {
namespace {

bool is_mode_b_admin_path(std::string_view path) noexcept {
    return path == "/admin" || path == "/hud" || path == "/v1/stats" ||
           path == "/v1/stats/history" || path == "/v1/logs" || path == "/v1/models" ||
           path == "/metrics" || path == "/admin/events" || path == "/admin/requests" ||
           (path.starts_with("/admin/requests/") && path.ends_with("/cancel")) ||
           path == "/admin/drain" || path == "/admin/resume" || path == "/admin/cache/flush" ||
           path == "/admin/cache/park" ||
           path == "/admin/models/load" || path == "/admin/models/unload" ||
           path == "/admin/models/sleep" || path == "/admin/models/wake" ||
           path == "/admin/lora/load" || path == "/admin/lora/unload" || path == "/admin/limits";
}

bool is_mode_b_public_path(std::string_view path) noexcept {
    return path == "/livez" || path == "/readyz" || path == "/ready" || path == "/health" ||
           path == "/openapi.json" || path == "/" || path == "/index.html" ||
           path == "/v1/stats" || path == "/v1/models" ||
           (path.starts_with("/v1/models/") && path != "/v1/models/load" &&
            path != "/v1/models/unload") ||
           path == "/v1/chat/completions" || path == "/v1/completions" ||
           path == "/v1/messages" || path == "/v1/messages/count_tokens" ||
           path == "/v1/responses" || path == "/v1/cowork/exec" ||
           path == "/v1/cowork/input" || path == "/v1/cowork/input/state" ||
           path == "/v1/cowork/screen";
}

bool is_mode_a_public_path(std::string_view path) noexcept {
    return is_mode_b_public_path(path) || path == "/hud" || path == "/v1/stats/history" ||
           path == "/v1/logs" || path == "/metrics";
}

bool is_public_post_path(std::string_view path) noexcept {
    return path == "/v1/chat/completions" || path == "/v1/completions" ||
           path == "/v1/messages" || path == "/v1/messages/count_tokens" ||
           path == "/v1/responses";
}

std::string_view allowed_public_methods(std::string_view path, bool cors_enabled) noexcept {
    if (is_public_post_path(path)) return cors_enabled ? "POST, OPTIONS" : "POST";
    return cors_enabled ? "GET, OPTIONS" : "GET";
}

bool admin_path_needs_key(std::string_view path) noexcept {
    return path != "/admin" && path != "/hud";
}

ApiProtocol protocol_for_path(std::string_view path) noexcept {
    if (path == "/v1/messages" || path == "/v1/messages/count_tokens") {
        return ApiProtocol::anthropic_messages;
    }
    if (path == "/v1/responses") return ApiProtocol::openai_responses;
    if (path == "/v1/completions") return ApiProtocol::legacy_completions;
    return ApiProtocol::chat_completions;
}

bool hosts_collide(std::string_view a, std::string_view b) noexcept {
    const std::string la = parse::ascii_lower(parse::trim_ascii(a));
    const std::string lb = parse::ascii_lower(parse::trim_ascii(b));
    return la == lb || la == "0.0.0.0" || lb == "0.0.0.0" || la == "::" || lb == "::";
}

int parse_sse_limit(std::string_view query) noexcept {
    const std::string_view raw = extract_query_param(query, "n");
    if (raw.empty()) return 0;
    int val = 0;
    const auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), val, 10);
    if (ec != std::errc{} || ptr != raw.data() + raw.size() || val <= 0) return 0;
    return std::min(val, 10000);
}

std::filesystem::path canonicalize_lora_dir(const std::filesystem::path& p) {
    if (p.empty()) return {};
    std::error_code ec;
    const std::filesystem::path canon = std::filesystem::canonical(p, ec);
    if (ec || !std::filesystem::is_directory(canon, ec)) {
        throw std::invalid_argument("--lora-dir does not exist or is not a directory");
    }
    return canon;
}

HistorySample collect_history_sample(const ModelRouter& router) {
    HistorySample hs{};
    hs.ts_utc = os::utc_time_iso8601_ms();
    hs.ts_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
                   .count();
    const std::vector<ModelSnapshot> snaps = router.list();
    std::vector<int> devs;
    for (const ModelSnapshot& s : snaps) {
        if (s.state == ModelState::ready) {
            hs.running += s.queue.running;
            hs.waiting += s.queue.waiting;
        }
        for (int d : s.device_indices) {
            if (std::find(devs.begin(), devs.end(), d) == devs.end()) devs.push_back(d);
        }
        if (s.state == ModelState::ready && s.live.has_value()) {
            const LiveStats& l = *s.live;
            hs.kv_used_tokens = l.used_ctx_tokens;
            hs.kv_max_tokens = l.max_ctx_tokens;
            hs.batch_size = std::max(hs.batch_size, l.batch_size_current);
            if (l.max_ctx_tokens > 0) {
                hs.kv_l1_ratio = std::clamp(static_cast<double>(l.used_ctx_tokens) /
                                                static_cast<double>(l.max_ctx_tokens),
                                            0.0, 1.0);
            }
            if (l.parking.host.has_value() && l.parking.host->budget_bytes > 0) {
                hs.kv_l2_ratio = std::clamp(static_cast<double>(l.parking.host->used_bytes) /
                                                static_cast<double>(l.parking.host->budget_bytes),
                                            0.0, 1.0);
            }
            if (l.parking.disk.has_value() && l.parking.disk->budget_bytes > 0) {
                hs.kv_l3_ratio = std::clamp(static_cast<double>(l.parking.disk->used_bytes) /
                                                static_cast<double>(l.parking.disk->budget_bytes),
                                            0.0, 1.0);
            }
            const GenerateStats& lr = l.last_request;
            if (lr.decode_s > 0.0 && lr.generated_tokens > 1) {
                hs.decode_tok_s = static_cast<double>(lr.generated_tokens - 1) / lr.decode_s;
            }
            const int pref = std::max(0, lr.prompt_tokens - lr.reused_tokens);
            if (lr.prefill_s > 0.0 && pref > 0) {
                hs.prefill_tok_s = static_cast<double>(pref) / lr.prefill_s;
            }
            if (lr.spec_rounds > 0) {
                hs.spec_accept_rate = static_cast<double>(lr.spec_accepted_tokens) /
                                      static_cast<double>(lr.spec_rounds);
            }
        }
    }
    std::sort(devs.begin(), devs.end());
    const telemetry::Snapshot sys_snap = telemetry::sample(devs.empty() ? 0 : devs[0]);
    hs.ram_used_bytes = sys_snap.system.ram_used_bytes;
    hs.ram_total_bytes = sys_snap.system.ram_total_bytes;
    hs.cpu_pct = sys_snap.system.cpu_pct;

    if (devs.empty()) devs.push_back(0);
    for (int d : devs) {
        const telemetry::GpuMetrics gm = (d == devs[0]) ? sys_snap.gpu : telemetry::sample_gpu(d);
        hs.gpus.push_back(GpuHistorySample{
            .device_index = d,
            .vram_used_bytes = gm.vram_used_bytes,
            .vram_total_bytes = gm.vram_total_bytes,
            .util_pct = gm.util_pct,
            .mem_util_pct = gm.mem_util_pct,
            .temp_c = gm.temp_c,
            .power_w = gm.power_w,
            .throttle_mask = gm.throttle_reasons_mask,
        });
    }
    return hs;
}

}  // namespace

struct Server::Impl {
    ModelRouter& router;
    Metrics metrics;
    std::shared_ptr<StatsHistory> stats_history;
    RateLimiter rate_limiter;
    const std::string api_key;
    const std::string admin_api_key;
    const std::string cors_origin;
    const std::string admin_host;
    const std::string default_lang;
    const int configured_admin_port;
    const bool has_admin_listener;
    const bool zdr;
    const bool cowork_shell;
    const std::string cowork_token;
    std::atomic<bool> cowork_input_enabled{false};
    std::mutex cowork_input_mu;
    const bool lazy_models;
    const int stats_interval_ms;
    const AsyncServerOptions http_opts;
    std::atomic<ServerPhase> phase;
    std::mutex drain_mu;
    std::condition_variable drain_cv;
    uint64_t drain_epoch = 0;
    ChatService chat;
    std::unique_ptr<Admin> admin;
    std::unique_ptr<AsyncServer> public_server;
    std::unique_ptr<AsyncServer> admin_server;
    std::string bound_public_host;
    std::mutex stop_mu;

    Impl(ModelRouter& router_in, ServerOptions options)
        : router(router_in),
          stats_history(std::make_shared<StatsHistory>(options.stats_history_capacity,
                                                       options.stats_history_interval_ms,
                                                       options.zdr)),
          rate_limiter(options.rpm_limit, options.tpm_limit),
          api_key(options.api_key),
          admin_api_key(options.admin_api_key),
          cors_origin(options.cors_origin),
          admin_host(options.admin_host.empty() ? std::string("127.0.0.1") : options.admin_host),
          default_lang(options.default_lang.empty() ? std::string("en") : options.default_lang),
          configured_admin_port(options.admin_port),
          has_admin_listener(options.admin_port > 0 || options.separate_admin_listener),
          zdr(options.zdr),
          cowork_shell(options.cowork_shell && !options.cowork_token.empty()),
          cowork_token(options.cowork_token),
          lazy_models(options.lazy_models),
          stats_interval_ms(options.stats_history_interval_ms),
          http_opts(options.http),
          phase(options.initially_ready ? ServerPhase::ready : ServerPhase::loading),
          chat(router, metrics, options, stats_history.get(), &rate_limiter,
               [this] { notify_drain_waiters(); }) {
        if (cors_origin.find_first_of(std::string_view("\r\n\0", 3)) != std::string::npos) {
            throw std::invalid_argument("cors_origin must not contain CR, LF, or NUL");
        }
        if (configured_admin_port < 0 || configured_admin_port > 65535) {
            throw std::invalid_argument("admin_port must be in [0, 65535]");
        }
        const std::filesystem::path canon_lora = canonicalize_lora_dir(options.lora_dir);

        AdminDeps adeps{};
        adeps.router = &router;
        adeps.metrics = &metrics;
        adeps.rate_limiter = &rate_limiter;
        adeps.get_phase = [this] { return phase.load(std::memory_order_acquire); };
        adeps.enter_drain = [this] { return enter_drain(); };
        adeps.resume_from_drain = [this] { return resume_from_drain(); };
        adeps.wait_drain = [this](uint64_t ep, double t) { return wait_drain(ep, t); };
        adeps.in_flight_count = [this] { return chat.active_requests(); };
        adeps.set_max_connections = [this](int n) {
            if (public_server) public_server->set_max_connections(n);
        };
        adeps.protocol_for_job = [this](std::string_view id) { return chat.protocol_for_job(id); };
        adeps.canonical_lora_dir = canon_lora;
        adeps.initial_limits = RuntimeLimits{
            .max_queue = router.max_queue(),
            .max_batch = std::max(1, router.active_max_batch()),
            .max_connections = std::max(1, http_opts.max_connections),
            .rpm_limit = std::max(0, options.rpm_limit),
            .tpm_limit = std::max(0, options.tpm_limit),
        };
        adeps.zdr = zdr;
        admin = std::make_unique<Admin>(std::move(adeps));

        auto make_server = [&](bool is_admin_listener) {
            return std::make_unique<AsyncServer>(
                http_opts,
                [this, is_admin_listener](const HttpRequest& req) {
                    return is_fast_route(req, is_admin_listener);
                },
                [this, is_admin_listener](const HttpRequest& req) {
                    return handle_fast(req, is_admin_listener);
                },
                [this, is_admin_listener](HttpRequest req, AsyncResponseHandle handle) {
                    handle_async(std::move(req), std::move(handle), is_admin_listener);
                });
        };
        public_server = make_server(false);
        if (has_admin_listener) admin_server = make_server(true);
    }

    ~Impl() noexcept { shutdown_drain(0.0); }

    void notify_drain_waiters() noexcept {
        std::lock_guard lk(drain_mu);
        drain_cv.notify_all();
    }

    uint64_t enter_drain() noexcept {
        std::lock_guard lk(drain_mu);
        const ServerPhase cur = phase.load(std::memory_order_acquire);
        if (cur == ServerPhase::ready) {
            phase.store(ServerPhase::draining, std::memory_order_release);
            metrics.set_draining(true);
            ++drain_epoch;
            drain_cv.notify_all();
        }
        return drain_epoch;
    }

    bool resume_from_drain() noexcept {
        std::lock_guard lk(drain_mu);
        const ServerPhase cur = phase.load(std::memory_order_acquire);
        if (cur != ServerPhase::draining) return false;
        phase.store(ServerPhase::ready, std::memory_order_release);
        metrics.set_draining(false);
        ++drain_epoch;
        drain_cv.notify_all();
        return true;
    }

    bool wait_drain(uint64_t expected_epoch, double timeout_s) noexcept {
        if (timeout_s <= 0.0) return chat.active_requests() > 0;
        std::unique_lock lk(drain_mu);
        const auto deadline =
            Clock::now() + std::chrono::duration_cast<Clock::duration>(
                               std::chrono::duration<double>(timeout_s));
        drain_cv.wait_until(lk, deadline, [&] {
            return chat.active_requests() <= 0 || drain_epoch != expected_epoch ||
                   phase.load(std::memory_order_acquire) == ServerPhase::stopped;
        });
        return chat.active_requests() > 0 && drain_epoch == expected_epoch &&
               phase.load(std::memory_order_acquire) == ServerPhase::draining;
    }

    bool route_allowed(std::string_view path, bool is_admin_listener) const noexcept {
        if (!has_admin_listener) return is_mode_a_public_path(path);
        return is_admin_listener ? is_mode_b_admin_path(path) : is_mode_b_public_path(path);
    }

    bool is_fast_route(const HttpRequest& req, bool is_admin_listener) const noexcept {
        if (req.method == "OPTIONS") return true;
        if (req.method != "GET") return false;
        if (req.path == "/admin/events") return false;
        if (!route_allowed(req.path, is_admin_listener)) return true;
        return req.path == "/livez" || req.path == "/readyz" || req.path == "/ready" ||
               req.path == "/health" || req.path == "/openapi.json" || req.path == "/metrics" ||
               req.path == "/v1/models" || req.path.starts_with("/v1/models/") || req.path == "/" ||
               req.path == "/index.html" || req.path == "/hud" || req.path == "/admin" ||
               req.path == "/v1/stats" || req.path == "/v1/stats/history" ||
               req.path == "/v1/logs" || req.path == "/admin/requests" ||
               req.path == "/admin/limits" || req.path == "/v1/cowork/input/state" ||
               req.path == "/v1/cowork/screen";
    }

    std::vector<std::pair<std::string, std::string>> base_headers(
        const std::string& req_id, const TraceContext& trace, bool is_admin_listener) const {
        std::vector<std::pair<std::string, std::string>> hdrs;
        hdrs.emplace_back("X-Request-Id", req_id);
        hdrs.emplace_back("traceparent", format_traceparent(trace));
        if (is_admin_listener) {
            hdrs.emplace_back("X-Frame-Options", "DENY");
            hdrs.emplace_back("Content-Security-Policy", "frame-ancestors 'none'");
        } else if (!cors_origin.empty()) {
            hdrs.emplace_back("Access-Control-Allow-Origin", cors_origin);
        }
        return hdrs;
    }

    bool prepare_request(const HttpRequest& req, bool is_admin_listener, std::string& req_id,
                         TraceContext& trace,
                         std::vector<std::pair<std::string, std::string>>& hdrs,
                         HttpResponse& reject_out, std::string& presented_key_out) {
        trace = parse_or_create_traceparent(req.header("traceparent"));
        bool invalid_crlf = false;
        req_id = resolve_request_id(req.header("X-Request-Id"), invalid_crlf);
        if (invalid_crlf) {
            metrics.record_rejection(400, RejectReason::bad_request);
            hdrs.clear();
            if (is_admin_listener) {
                hdrs.emplace_back("X-Frame-Options", "DENY");
                hdrs.emplace_back("Content-Security-Policy", "frame-ancestors 'none'");
            } else if (!cors_origin.empty()) {
                hdrs.emplace_back("Access-Control-Allow-Origin", cors_origin);
            }
            reject_out = make_json_response(
                400, protocol_error_body(protocol_for_path(req.path), 400,
                                         "invalid X-Request-Id header", "X-Request-Id"),
                hdrs);
            return false;
        }
        hdrs = base_headers(req_id, trace, is_admin_listener);

        if (is_admin_listener) {
            if (req.method == "OPTIONS") {
                metrics.record_rejection(403, RejectReason::forbidden);
                reject_out = make_json_response(403, error_body(403, "admin CORS disabled"), hdrs);
                return false;
            }
            if (is_loopback_host(admin_host) && !is_loopback_host_header(req.header("Host"))) {
                metrics.record_rejection(403, RejectReason::forbidden);
                reject_out = make_json_response(
                    403, error_body(403, "invalid Host header for loopback admin"), hdrs);
                return false;
            }
            if (!is_same_origin_or_absent(req.header("Origin"), req.header("Host"))) {
                metrics.record_rejection(403, RejectReason::forbidden);
                reject_out = make_json_response(403, error_body(403, "cross-origin request blocked"),
                                                hdrs);
                return false;
            }
            if (has_forbidden_query_key(req.query)) {
                metrics.record_rejection(401, RejectReason::unauthorized);
                hdrs.emplace_back("WWW-Authenticate", "Bearer");
                reject_out = make_json_response(
                    401, error_body(401, "API keys in query string are forbidden"), hdrs);
                return false;
            }
            presented_key_out = std::string(presented_admin_key(
                req.header("X-Admin-Key"), req.header("X-API-Key"), req.header("Authorization")));
            if (!admin_api_key.empty() && admin_path_needs_key(req.path) &&
                !keys_match(presented_key_out, admin_api_key)) {
                metrics.record_rejection(401, RejectReason::unauthorized);
                hdrs.emplace_back("WWW-Authenticate", "Bearer");
                reject_out =
                    make_json_response(401, error_body(401, "missing or invalid admin API key"),
                                       hdrs);
                return false;
            }
            return true;
        }

        presented_key_out =
            std::string(presented_key(req.header("x-api-key"), req.header("Authorization")));
        if (req.method == "OPTIONS") return true;
        if (public_route_needs_key(req.path) && has_forbidden_query_key(req.query)) {
            metrics.record_rejection(401, RejectReason::unauthorized);
            hdrs.emplace_back("WWW-Authenticate", "Bearer");
            reject_out = make_json_response(
                401,
                protocol_error_body(protocol_for_path(req.path), 401,
                                    "API keys in query string are forbidden"),
                hdrs);
            return false;
        }
        if (!api_key.empty() && public_route_needs_key(req.path) &&
            !keys_match(presented_key_out, api_key)) {
            metrics.record_rejection(401, RejectReason::unauthorized);
            hdrs.emplace_back("WWW-Authenticate", "Bearer");
            reject_out = make_json_response(
                401,
                protocol_error_body(protocol_for_path(req.path), 401, "missing or invalid API key"),
                hdrs);
            return false;
        }
        return true;
    }

    HttpResponse handle_options(std::string_view path,
                                std::vector<std::pair<std::string, std::string>> hdrs) const {
        HttpResponse res;
        res.headers = std::move(hdrs);
        if (cors_origin.empty()) {
            res.status = 405;
            if (route_allowed(path, false)) {
                res.set_header("Allow", std::string(allowed_public_methods(path, false)));
            }
            res.body = dump(error_body(405, "CORS preflight disabled"));
            return res;
        }
        res.status = 204;
        res.set_header("Access-Control-Allow-Origin", cors_origin);
        res.set_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        res.set_header("Access-Control-Allow-Headers",
                       "Authorization, Content-Type, X-API-Key, X-Request-Id, "
                       "X-Seppia-Cache-Namespace, anthropic-version, traceparent");
        res.set_header("Access-Control-Max-Age", "86400");
        return res;
    }

    HttpResponse serve_html(const HttpRequest& req, std::string_view tmpl, bool read_only,
                            std::vector<std::pair<std::string, std::string>> hdrs,
                            bool with_cowork = false) const {
        const std::string_view q_lang = extract_query_param(req.query, "lang");
        const std::string_view matched_query = match_locale(q_lang);
        const std::string_view loc = resolve_locale(q_lang, req.header("Cookie"),
                                                    req.header("Accept-Language"), default_lang);
        HttpResponse res;
        res.status = 200;
        res.content_type = "text/html; charset=utf-8";
        res.headers = std::move(hdrs);
        res.set_header("Cache-Control", "no-cache");
        if (!matched_query.empty()) {
            res.set_header("Set-Cookie",
                           "seppia_lang=" + std::string(matched_query) + "; Path=/; SameSite=Lax");
        }
        res.body = render_localized_html(tmpl, loc, read_only);
        if (with_cowork && cowork_shell && !cowork_token.empty()) {
            std::string boot = "<script>window.__SEPPIA_COWORK__={shell:true,token:\"";
            boot += cowork_token;
            boot += "\"};</script>";
            const std::size_t end = res.body.rfind("</body>");
            if (end != std::string::npos) res.body.insert(end, boot);
            else res.body += boot;
        }
        return res;
    }

    HttpResponse handle_fast(const HttpRequest& req, bool is_admin_listener) {
        const std::string_view p = req.path;
        if (req.method != "OPTIONS" && !route_allowed(p, is_admin_listener)) {
            metrics.record_rejection(404, RejectReason::not_found);
            std::vector<std::pair<std::string, std::string>> h;
            if (is_admin_listener) {
                h.emplace_back("X-Frame-Options", "DENY");
                h.emplace_back("Content-Security-Policy", "frame-ancestors 'none'");
            }
            return make_json_response(404, error_body(404, "no route for GET " + req.path),
                                      std::move(h));
        }
        std::string req_id;
        std::string presented;
        TraceContext trace{};
        std::vector<std::pair<std::string, std::string>> hdrs;
        HttpResponse reject;
        if (!prepare_request(req, is_admin_listener, req_id, trace, hdrs, reject, presented)) {
            return reject;
        }
        if (req.method == "OPTIONS") return handle_options(p, std::move(hdrs));

        const ServerPhase cur_phase = phase.load(std::memory_order_acquire);
        const bool is_draining =
            (cur_phase == ServerPhase::draining || cur_phase == ServerPhase::stopped);
        const int ready_models = router.ready_count();
        const bool is_ready =
            (cur_phase == ServerPhase::ready && (ready_models > 0 || lazy_models));

        if (p == "/livez") {
            return make_json_response(200, Json{{"status", "ok"}, {"alive", true}}, std::move(hdrs));
        }
        if (p == "/ready" || p == "/readyz") {
            if (!is_ready) hdrs.emplace_back("Retry-After", "2");
            const char* st = is_ready ? "ok" : (is_draining ? "draining" : "loading");
            return make_json_response(
                is_ready ? 200 : 503,
                Json{{"status", st}, {"ready", is_ready}, {"models_ready", ready_models}},
                std::move(hdrs));
        }
        if (p == "/health") {
            return make_json_response(200, chat.health_json(is_ready, is_draining), std::move(hdrs));
        }
        if (p == "/openapi.json") {
            HttpResponse res;
            res.status = 200;
            res.content_type = "application/json; charset=utf-8";
            res.headers = std::move(hdrs);
            res.body = openapi_spec_json();
            return res;
        }
        if (p == "/metrics") {
            HttpResponse res;
            res.status = 200;
            res.content_type = "text/plain; version=0.0.4; charset=utf-8";
            res.headers = std::move(hdrs);
            res.body = metrics.render_prometheus(&router);
            return res;
        }
        if (p == "/" || p == "/index.html") {
            return serve_html(req, k_web_ui_html, false, std::move(hdrs), true);
        }
        if (p == "/hud") {
            return serve_html(req, k_admin_ui_html, !is_admin_listener, std::move(hdrs));
        }
        if (p == "/admin") {
            return serve_html(req, k_admin_ui_html, false, std::move(hdrs));
        }
        if (p == "/v1/models") {
            return make_json_response(200, chat.models_list_json(), std::move(hdrs));
        }
        if (p.starts_with("/v1/models/")) {
            const std::string_view mid = p.substr(11);
            if (auto card = chat.model_card_by_id(mid)) {
                return make_json_response(200, *card, std::move(hdrs));
            }
            metrics.record_rejection(404, RejectReason::unknown_model);
            return make_json_response(
                404, error_body(404, "model not found: " + std::string(mid), "model"),
                std::move(hdrs));
        }
        if (p == "/v1/stats") {
            return make_json_response(200, chat.live_stats_json(), std::move(hdrs));
        }
        if (p == "/v1/stats/history") {
            return make_json_response(200, stats_history->history_json(&metrics), std::move(hdrs));
        }
        if (p == "/v1/logs") {
            Json arr = Json::array();
            if (!zdr) {
                for (const log::Entry& e : log::recent(200)) {
                    arr.push_back(Json{
                        {"seq", e.seq},
                        {"time", e.time},
                        {"ts_utc", e.ts_utc},
                        {"level", e.level},
                        {"msg", e.message},
                        {"request_id", e.request_id},
                        {"trace_id", e.trace_id},
                        {"span_id", e.span_id},
                        {"model", e.model},
                    });
                }
            }
            return make_json_response(200, Json{{"logs", std::move(arr)}}, std::move(hdrs));
        }
        if (p == "/v1/cowork/input/state") {
            if (!cowork_shell) {
                metrics.record_rejection(404, RejectReason::not_found);
                return make_json_response(
                    404,
                    error_body(404, "cowork shell disabled (start seppia with --cowork-shell)"),
                    std::move(hdrs));
            }
            if (!is_same_origin_or_absent(req.header("Origin"), req.header("Host"))) {
                metrics.record_rejection(403, RejectReason::forbidden);
                return make_json_response(403, error_body(403, "cross-origin request blocked"),
                                          std::move(hdrs));
            }
            if (!keys_match(parse::trim_ascii(req.header("X-Cowork-Token")), cowork_token)) {
                metrics.record_rejection(403, RejectReason::forbidden);
                return make_json_response(
                    403, error_body(403, "invalid or missing X-Cowork-Token"), std::move(hdrs));
            }
            Json j = Json::object();
            j["available"] = tools::desktop_input_supported();
            j["enabled"] = cowork_input_enabled.load(std::memory_order_acquire);
            return make_json_response(200, j, std::move(hdrs));
        }
        if (p == "/v1/cowork/screen") {
            // Capture de l'ecran PRIMAIRE (celui que pilote l'input) en JPEG : Stream Desktop
            // ne depend plus du choix d'ecran du navigateur (multi-ecrans).
            if (!cowork_shell) {
                metrics.record_rejection(404, RejectReason::not_found);
                return make_json_response(
                    404,
                    error_body(404, "cowork shell disabled (start seppia with --cowork-shell)"),
                    std::move(hdrs));
            }
            if (!is_same_origin_or_absent(req.header("Origin"), req.header("Host"))) {
                metrics.record_rejection(403, RejectReason::forbidden);
                return make_json_response(403, error_body(403, "cross-origin request blocked"),
                                          std::move(hdrs));
            }
            if (!keys_match(parse::trim_ascii(req.header("X-Cowork-Token")), cowork_token)) {
                metrics.record_rejection(403, RejectReason::forbidden);
                return make_json_response(
                    403, error_body(403, "invalid or missing X-Cowork-Token"), std::move(hdrs));
            }
            int max_w = 1280, quality = 80;
            const auto parse_q = [&](std::string_view key, int lo, int hi, int def) {
                const std::string_view v = extract_query_param(req.query, key);
                int out = def;
                if (!v.empty()) {
                    int parsed = 0;
                    const auto [ptr, ec] = std::from_chars(v.data(), v.data() + v.size(), parsed);
                    if (ec == std::errc{} && ptr == v.data() + v.size()) out = parsed;
                }
                return std::clamp(out, lo, hi);
            };
            max_w = parse_q("w", 320, 3840, 1280);
            quality = parse_q("q", 40, 95, 80);
            const tools::DesktopCapture cap = tools::desktop_capture_primary(max_w, quality);
            if (!cap.ok) {
                metrics.record_rejection(500, RejectReason::internal_error);
                return make_json_response(500, error_body(500, "screen capture failed: " + cap.error),
                                          std::move(hdrs));
            }
            HttpResponse res;
            res.status = 200;
            res.content_type = "image/jpeg";
            res.headers = std::move(hdrs);
            res.set_header("Cache-Control", "no-store");
            res.set_header("X-Seppia-Screen", std::to_string(cap.width) + "x" + std::to_string(cap.height));
            res.body = cap.jpeg;
            return res;
        }
        if (is_admin_listener && (p == "/admin/requests" || p == "/admin/limits")) {
            return admin->handle(req, std::move(hdrs));
        }
        metrics.record_rejection(404, RejectReason::not_found);
        return make_json_response(404, error_body(404, "no route for GET " + req.path),
                                  std::move(hdrs));
    }

    void handle_async(HttpRequest req, AsyncResponseHandle handle, bool is_admin_listener) {
        const std::string_view p = req.path;
        if (!route_allowed(p, is_admin_listener)) {
            metrics.record_rejection(404, RejectReason::not_found);
            std::vector<std::pair<std::string, std::string>> h;
            if (is_admin_listener) {
                h.emplace_back("X-Frame-Options", "DENY");
                h.emplace_back("Content-Security-Policy", "frame-ancestors 'none'");
            }
            handle.send(make_json_response(
                404, error_body(404, "no route for " + req.method + " " + req.path), std::move(h)));
            return;
        }
        std::string req_id;
        std::string presented;
        TraceContext trace{};
        std::vector<std::pair<std::string, std::string>> hdrs;
        HttpResponse reject;
        if (!prepare_request(req, is_admin_listener, req_id, trace, hdrs, reject, presented)) {
            handle.send(std::move(reject));
            return;
        }

        if (is_admin_listener) {
            if (req.method == "GET" && p == "/admin/events") {
                const int max_ev = parse_sse_limit(req.query);
                if (!stats_history->attach_sse(handle, std::move(hdrs), max_ev)) {
                    metrics.record_rejection(503, RejectReason::server_busy);
                    handle.send(make_json_response(
                        503, error_body(503, "max admin SSE subscribers reached")));
                }
                return;
            }
            handle.send(admin->handle(req, std::move(hdrs)));
            return;
        }

        if (req.method != "POST" || !is_public_post_path(p)) {
            metrics.record_rejection(405, RejectReason::bad_request);
            hdrs.emplace_back("Allow", std::string(allowed_public_methods(p, !cors_origin.empty())));
            handle.send(make_json_response(
                405, error_body(405, "method not allowed for " + req.path), std::move(hdrs)));
            return;
        }

        const ServerPhase cur_phase = phase.load(std::memory_order_acquire);
        if (cur_phase == ServerPhase::draining || cur_phase == ServerPhase::stopped) {
            metrics.record_rejection(503, RejectReason::draining);
            hdrs.emplace_back("Retry-After", "2");
            handle.send(make_json_response(
                503, protocol_error_body(protocol_for_path(p), 503, "server is draining"),
                std::move(hdrs)));
            return;
        }
        if (cur_phase == ServerPhase::loading) {
            metrics.record_rejection(503, RejectReason::server_busy);
            hdrs.emplace_back("Retry-After", "2");
            handle.send(make_json_response(
                503, protocol_error_body(protocol_for_path(p), 503, "server is loading models"),
                std::move(hdrs)));
            return;
        }

        if (p == "/v1/chat/completions") {
            chat.handle_protocol(std::move(req), std::move(handle), ApiProtocol::chat_completions,
                                 std::move(req_id), trace, std::move(hdrs), presented);
        } else if (p == "/v1/completions") {
            chat.handle_protocol(std::move(req), std::move(handle), ApiProtocol::legacy_completions,
                                 std::move(req_id), trace, std::move(hdrs), presented);
        } else if (p == "/v1/messages") {
            chat.handle_protocol(std::move(req), std::move(handle), ApiProtocol::anthropic_messages,
                                 std::move(req_id), trace, std::move(hdrs), presented);
        } else if (p == "/v1/messages/count_tokens") {
            chat.handle_count_tokens(std::move(req), std::move(handle), std::move(hdrs));
        } else if (p == "/v1/responses") {
            chat.handle_protocol(std::move(req), std::move(handle), ApiProtocol::openai_responses,
                                 std::move(req_id), trace, std::move(hdrs), presented);
        } else if (p == "/v1/cowork/exec") {
            handle_cowork_exec(std::move(req), std::move(handle), std::move(hdrs));
        } else if (p == "/v1/cowork/input/state") {
            handle_cowork_input_state(std::move(req), std::move(handle), std::move(hdrs));
        } else if (p == "/v1/cowork/input") {
            handle_cowork_input(std::move(req), std::move(handle), std::move(hdrs));
        } else {
            metrics.record_rejection(404, RejectReason::not_found);
            handle.send(make_json_response(404, error_body(404, "no route for POST " + req.path),
                                           std::move(hdrs)));
        }
    }

    struct CoworkShellResult {
        int code = -1;
        std::string output;
    };

    static CoworkShellResult run_cowork_command(const std::string& command) {
        CoworkShellResult result;
#ifdef _WIN32
        // cmd.exe avec stdout/stderr rediriges vers un fichier temporaire (et non un pipe de
        // _popen) : une app GUI lancee par 'start' herite des handles et garderait un pipe
        // ouvert, bloquant le shell de l'agent jusqu'a la fermeture de l'app. Avec un fichier
        // (FILE_FLAG_DELETE_ON_CLOSE : efface quand tous les handles sont fermes), on attend
        // seulement cmd, puis on relit tout ce qu'il a ecrit (commandes multiples, pipes...).
        static std::atomic<unsigned long long> tmp_seq{0};
        const char* tmp_dir = std::getenv("TEMP");
        std::string tmp = (tmp_dir && *tmp_dir) ? std::string(tmp_dir) : std::string(".");
        if (tmp.back() != '\\' && tmp.back() != '/') tmp.push_back('\\');
        tmp += "seppia_cowork_" + std::to_string(GetCurrentProcessId()) + "_" +
               std::to_string(tmp_seq.fetch_add(1, std::memory_order_relaxed)) + ".tmp";
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE hout = CreateFileA(tmp.c_str(), GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa,
                                  CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                                  nullptr);
        if (hout == INVALID_HANDLE_VALUE) {
            result.output = "failed to create shell output file";
            return result;
        }
        HANDLE hnul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                  OPEN_EXISTING, 0, nullptr);
        STARTUPINFOA si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        si.hStdInput = (hnul != INVALID_HANDLE_VALUE) ? hnul : hout;
        si.hStdOutput = hout;
        si.hStdError = hout;
        std::string cmdline = "cmd.exe /d /s /c \"" + command + "\"";
        std::vector<char> cmdbuf(cmdline.begin(), cmdline.end());
        cmdbuf.push_back('\0');
        PROCESS_INFORMATION pi{};
        const BOOL started = CreateProcessA(nullptr, cmdbuf.data(), nullptr, nullptr, TRUE,
                                            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        if (hnul != INVALID_HANDLE_VALUE) CloseHandle(hnul);
        if (!started) {
            CloseHandle(hout);
            result.output = "failed to start shell";
            return result;
        }
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD exit_code = 0;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        result.code = static_cast<int>(exit_code);
        std::string out;
        SetFilePointer(hout, 0, nullptr, FILE_BEGIN);
        char buf[4096];
        DWORD got = 0;
        while (ReadFile(hout, buf, sizeof(buf), &got, nullptr) && got > 0) {
            out.append(buf, got);
            if (out.size() > 262144) out.erase(0, out.size() - 262144);
        }
        CloseHandle(hout);
#else
        std::string full = command;
        full += " 2>&1";
        FILE* pipe = popen(full.c_str(), "r");
        if (!pipe) {
            result.output = "failed to start shell";
            return result;
        }
        char buf[4096];
        std::string out;
        while (true) {
            const std::size_t n = std::fread(buf, 1, sizeof(buf), pipe);
            if (n == 0) break;
            out.append(buf, n);
            if (out.size() > 262144) out.erase(0, out.size() - 262144);
        }
        const int rc = pclose(pipe);
        result.code = (rc == -1) ? -1 : (rc >> 8);
#endif
        if (out.size() > 20000) {
            result.output = "...(tronque)...\n" + out.substr(out.size() - 20000);
        } else {
            result.output = std::move(out);
        }
        return result;
    }

    void handle_cowork_exec(HttpRequest req, AsyncResponseHandle handle,
                            std::vector<std::pair<std::string, std::string>> hdrs) {
        if (!cowork_shell) {
            metrics.record_rejection(404, RejectReason::not_found);
            handle.send(make_json_response(
                404,
                error_body(404, "cowork shell disabled (start seppia with --cowork-shell)"),
                std::move(hdrs)));
            return;
        }
        if (!is_same_origin_or_absent(req.header("Origin"), req.header("Host"))) {
            metrics.record_rejection(403, RejectReason::forbidden);
            handle.send(
                make_json_response(403, error_body(403, "cross-origin request blocked"),
                                   std::move(hdrs)));
            return;
        }
        if (!keys_match(parse::trim_ascii(req.header("X-Cowork-Token")), cowork_token)) {
            metrics.record_rejection(403, RejectReason::forbidden);
            handle.send(make_json_response(
                403, error_body(403, "invalid or missing X-Cowork-Token"), std::move(hdrs)));
            return;
        }
        std::string command;
        // Parsing non jetant : le build MSVC n'a pas /EHsc, une exception (JSON invalide) ferait
        // terminer le serveur au lieu d'etre rattrapee par le catch.
        {
            const Json body = Json::parse(req.body, nullptr, false);
            if (!body.is_discarded() && body.is_object() && body.contains("command") &&
                body["command"].is_string()) {
                command = body["command"].get<std::string>();
            }
        }
        if (command.empty() || command.size() > 16384) {
            metrics.record_rejection(400, RejectReason::bad_request);
            handle.send(make_json_response(400, error_body(400, "missing string 'command'"),
                                           std::move(hdrs)));
            return;
        }
        log::info("cowork shell: " + command);
        auto promise = std::make_shared<std::promise<CoworkShellResult>>();
        std::future<CoworkShellResult> fut = promise->get_future();
        std::thread worker([promise, cmd_copy = command]() {
            try {
                promise->set_value(run_cowork_command(cmd_copy));
            } catch (...) {
                CoworkShellResult r;
                r.output = "internal error";
                promise->set_value(std::move(r));
            }
        });
        worker.detach();
        std::thread responder([fut = std::move(fut), handle = std::move(handle),
                               hdrs = std::move(hdrs)]() mutable {
            CoworkShellResult r;
            if (fut.wait_for(std::chrono::seconds(120)) == std::future_status::ready) {
                r = fut.get();
            } else {
                r.code = -1;
                r.output = "Timeout 120 s";
            }
            Json j = Json::object();
            j["code"] = r.code;
            j["output"] = r.output;
            handle.send(make_json_response(200, j, std::move(hdrs)));
        });
        responder.detach();
    }

    bool cowork_authorized(const HttpRequest& req, AsyncResponseHandle& handle,
                           std::vector<std::pair<std::string, std::string>>& hdrs) {
        if (!cowork_shell) {
            metrics.record_rejection(404, RejectReason::not_found);
            handle.send(make_json_response(
                404,
                error_body(404, "cowork shell disabled (start seppia with --cowork-shell)"),
                std::move(hdrs)));
            return false;
        }
        if (!is_same_origin_or_absent(req.header("Origin"), req.header("Host"))) {
            metrics.record_rejection(403, RejectReason::forbidden);
            handle.send(make_json_response(403, error_body(403, "cross-origin request blocked"),
                                           std::move(hdrs)));
            return false;
        }
        if (!keys_match(parse::trim_ascii(req.header("X-Cowork-Token")), cowork_token)) {
            metrics.record_rejection(403, RejectReason::forbidden);
            handle.send(make_json_response(
                403, error_body(403, "invalid or missing X-Cowork-Token"), std::move(hdrs)));
            return false;
        }
        return true;
    }

    void handle_cowork_input_state(HttpRequest req, AsyncResponseHandle handle,
                                   std::vector<std::pair<std::string, std::string>> hdrs) {
        if (!cowork_authorized(req, handle, hdrs)) return;
        bool enabled = false;
        bool valid = false;
        {
            const Json body = Json::parse(req.body, nullptr, false);
            if (!body.is_discarded() && body.is_object() && body.contains("enabled") &&
                body["enabled"].is_boolean()) {
                enabled = body["enabled"].get<bool>();
                valid = true;
            }
        }
        if (!valid) {
            metrics.record_rejection(400, RejectReason::bad_request);
            handle.send(make_json_response(400, error_body(400, "expected boolean 'enabled'"),
                                           std::move(hdrs)));
            return;
        }
        if (enabled && !tools::desktop_input_supported()) {
            metrics.record_rejection(400, RejectReason::bad_request);
            handle.send(make_json_response(
                400, error_body(400, "desktop input unsupported on this platform"),
                std::move(hdrs)));
            return;
        }
        cowork_input_enabled.store(enabled, std::memory_order_release);
        tools::desktop_input_set_active(enabled);
        log::info(enabled ? "cowork desktop input: ON (virtual agent cursor overlay + keyboard)"
                          : "cowork desktop input: OFF");
        Json j = Json::object();
        j["available"] = tools::desktop_input_supported();
        j["enabled"] = cowork_input_enabled.load(std::memory_order_acquire);
        handle.send(make_json_response(200, j, std::move(hdrs)));
    }

    void handle_cowork_input(HttpRequest req, AsyncResponseHandle handle,
                             std::vector<std::pair<std::string, std::string>> hdrs) {
        if (!cowork_authorized(req, handle, hdrs)) return;
        if (!cowork_input_enabled.load(std::memory_order_acquire)) {
            metrics.record_rejection(403, RejectReason::forbidden);
            handle.send(make_json_response(
                403,
                error_body(403, "desktop input is OFF (enable it in the web UI: Enable input ON/OFF)"),
                std::move(hdrs)));
            return;
        }
        std::vector<std::string> args;
        std::string line;
        {
            const Json body = Json::parse(req.body, nullptr, false);
            if (!body.is_discarded() && body.is_object() && body.contains("args") &&
                body["args"].is_array()) {
                for (const Json& a : body["args"]) {
                    if (a.is_string()) args.push_back(a.get<std::string>());
                }
            } else if (!body.is_discarded() && body.is_object() && body.contains("action") &&
                       body["action"].is_string()) {
                line = body["action"].get<std::string>();
                args = tools::split_desktop_input_line(line);
            }
        }
        if (args.empty()) {
            metrics.record_rejection(400, RejectReason::bad_request);
            handle.send(make_json_response(
                400, error_body(400, "missing 'action' string (e.g. \"click 100 200\")"),
                std::move(hdrs)));
            return;
        }
        if (line.empty()) {
            for (const std::string& a : args) {
                if (!line.empty()) line.push_back(' ');
                line += a;
            }
        }
        log::info("cowork input: " + line);
        std::mutex* mu = &cowork_input_mu;
        const auto t_recv = std::chrono::steady_clock::now();
        std::thread([args = std::move(args), handle = std::move(handle),
                     hdrs = std::move(hdrs), mu, t_recv]() mutable {
            tools::DesktopInputResult r;
            const auto t_start = std::chrono::steady_clock::now();
            {
                std::lock_guard lk(*mu);
                r = tools::run_desktop_input(args);
            }
            const auto t_end = std::chrono::steady_clock::now();
            Json j = Json::object();
            j["ok"] = r.ok;
            j["output"] = r.output;
            // Timings d'execution (ms) pour le banc de mesure de latence.
            j["wait_ms"] = static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                t_start - t_recv)
                                                .count()) /
                           1000.0;
            j["ms"] = static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(
                                            t_end - t_start)
                                            .count()) /
                       1000.0;
            handle.send(make_json_response(r.ok ? 200 : 400, j, std::move(hdrs)));
        }).detach();
    }

    void start_background_telemetry() {
        if (!zdr) {
            std::weak_ptr<StatsHistory> weak = stats_history;
            log::set_entry_sink([weak](const log::Entry& e) {
                if (auto sh = weak.lock()) sh->record_log(e);
            });
        }
        if (stats_history->capacity() > 0) {
            stats_history->start_sampler([this] { return collect_history_sample(router); },
                                         stats_interval_ms);
        }
    }

    bool bind(const std::string& host, int port) {
        if (configured_admin_port > 0 && port > 0 && configured_admin_port == port &&
            hosts_collide(host, admin_host)) {
            throw std::invalid_argument("--admin-port must not collide with --port on the same host");
        }
        bound_public_host = host;
        if (!public_server->bind(host, port)) return false;
        if (admin_server) {
            if (!admin_server->bind(admin_host, configured_admin_port)) {
                public_server->stop();
                return false;
            }
        }
        return true;
    }

    void shutdown_drain(double timeout_s) noexcept {
        std::lock_guard lk(stop_mu);
        if (phase.load(std::memory_order_acquire) == ServerPhase::stopped) return;
        {
            std::lock_guard dlk(drain_mu);
            phase.store(ServerPhase::draining, std::memory_order_release);
            metrics.set_draining(true);
            ++drain_epoch;
            drain_cv.notify_all();
        }
        router.begin_drain();
        if (timeout_s > 0.0) chat.wait_drained(timeout_s);
        stats_history->stop_sampler();
        log::set_entry_sink(nullptr);
        stats_history->close_all_sse();
        {
            std::lock_guard dlk(drain_mu);
            phase.store(ServerPhase::stopped, std::memory_order_release);
            ++drain_epoch;
            drain_cv.notify_all();
        }
        chat.close();
        if (admin_server) admin_server->stop();
        if (public_server) public_server->stop();
        router.close();
    }
};

Server::Server(ModelRouter& router, ServerOptions options)
    : impl_(std::make_unique<Impl>(router, std::move(options))) {}

Server::~Server() noexcept = default;

bool Server::bind(const std::string& host, int port) { return impl_->bind(host, port); }

int Server::port() const noexcept { return impl_->public_server ? impl_->public_server->port() : 0; }

int Server::admin_port() const noexcept {
    return impl_->admin_server ? impl_->admin_server->port() : 0;
}

bool Server::listen() {
    impl_->start_background_telemetry();
    if (impl_->admin_server) impl_->admin_server->start();
    impl_->public_server->run();
    return true;
}

void Server::start() {
    impl_->start_background_telemetry();
    if (impl_->admin_server) impl_->admin_server->start();
    impl_->public_server->start();
}

void Server::set_ready(bool ready) noexcept {
    std::lock_guard dlk(impl_->drain_mu);
    const ServerPhase cur = impl_->phase.load(std::memory_order_acquire);
    if (cur == ServerPhase::draining || cur == ServerPhase::stopped) return;
    impl_->phase.store(ready ? ServerPhase::ready : ServerPhase::loading,
                       std::memory_order_release);
}

void Server::begin_drain(double timeout_s) noexcept { impl_->shutdown_drain(timeout_s); }

void Server::stop() noexcept { impl_->shutdown_drain(0.0); }

ServerPhase Server::phase() const noexcept {
    return impl_->phase.load(std::memory_order_acquire);
}

ServerStats Server::stats() const noexcept {
    return impl_->public_server ? impl_->public_server->stats() : ServerStats{};
}

Metrics& Server::metrics() noexcept { return impl_->metrics; }

StatsHistory& Server::stats_history() noexcept { return *impl_->stats_history; }

RateLimiter& Server::rate_limiter() noexcept { return impl_->rate_limiter; }

const std::string& Server::model_id() const noexcept { return impl_->chat.model_id(); }

int Server::max_model_len() const noexcept { return impl_->chat.max_model_len(); }

}  // namespace seppia::serve
