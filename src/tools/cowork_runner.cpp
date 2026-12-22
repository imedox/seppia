// seppia-cowork-runner — pont de commandes local pour l'outil shell de Seppia Cowork.
//
// L'UI Seppia (servie par le PC "serveur" du reseau) appelle http://127.0.0.1:8004/
// depuis le navigateur de l'utilisateur : les commandes s'executent donc sur SON PC.
//
// Utilisation :
//   seppia-cowork-runner --server http://192.168.1.10:8003   (recommande : configure
//       l'origine autorisee et ouvre le navigateur avec le jeton deja rempli)
//   seppia-cowork-runner --origin http://192.168.1.10:8003 [--origin ...]
// Options : --port N (defaut 8004), --cwd DOSSIER, --no-open, --help

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <future>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

using Json = nlohmann::ordered_json;

constexpr int k_default_port = 8004;
constexpr int k_timeout_s = 120;
constexpr std::size_t k_max_command = 16384;

#ifdef _WIN32
using Socket = SOCKET;
using SockLen = int;
constexpr Socket k_invalid_socket = INVALID_SOCKET;
inline void close_socket(Socket s) noexcept { ::closesocket(s); }
#else
using Socket = int;
using SockLen = socklen_t;
constexpr Socket k_invalid_socket = -1;
inline void close_socket(Socket s) noexcept { ::close(s); }
#endif

std::string make_token() {
    static constexpr char k_hex[] = "0123456789abcdef";
    std::random_device rd;
    std::string out;
    out.reserve(48);
    for (int i = 0; i < 48; ++i) out.push_back(k_hex[rd() & 0xFu]);
    return out;
}

std::string trim_ascii(std::string_view s) {
    std::size_t a = 0;
    std::size_t b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) {
        --b;
    }
    return std::string(s.substr(a, b - a));
}

std::string lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool secure_equals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(static_cast<unsigned char>(a[i]) ^
                                           static_cast<unsigned char>(b[i]));
    }
    return diff == 0;
}

bool origin_allowed(std::string_view origin, const std::vector<std::string>& origins) {
    if (origin.empty()) return false;
    const std::string o = lower_ascii(origin);
    for (const std::string& a : origins) {
        if (lower_ascii(a) == o) return true;
    }
    return false;
}

struct Request {
    std::string method;
    std::string target;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;

    std::string_view header(std::string_view lname) const {
        for (const auto& [k, v] : headers) {
            if (k == lname) return v;
        }
        return {};
    }
};

bool read_request(Socket fd, Request& req) {
    std::string buf;
    char tmp[4096];
    std::size_t head_end = std::string::npos;
    while (head_end == std::string::npos) {
        const int n = ::recv(fd, tmp, static_cast<int>(sizeof(tmp)), 0);
        if (n <= 0) return false;
        buf.append(tmp, static_cast<std::size_t>(n));
        head_end = buf.find("\r\n\r\n");
        if (head_end == std::string::npos && buf.size() > 65536) return false;
    }
    const std::size_t line_end = buf.find("\r\n");
    if (line_end == std::string::npos) return false;
    const std::string first = buf.substr(0, line_end);
    const std::size_t sp1 = first.find(' ');
    const std::size_t sp2 =
        (sp1 == std::string::npos) ? std::string::npos : first.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) return false;
    req.method = first.substr(0, sp1);
    req.target = first.substr(sp1 + 1, sp2 - sp1 - 1);
    std::size_t pos = line_end + 2;
    while (pos < head_end) {
        const std::size_t eol = buf.find("\r\n", pos);
        if (eol == std::string::npos || eol > head_end) break;
        const std::string line = buf.substr(pos, eol - pos);
        pos = eol + 2;
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        req.headers.emplace_back(
            lower_ascii(trim_ascii(std::string_view(line).substr(0, colon))),
            trim_ascii(std::string_view(line).substr(colon + 1)));
    }
    std::size_t cl = 0;
    const std::string_view clv = req.header("content-length");
    if (!clv.empty()) {
        cl = static_cast<std::size_t>(std::strtoull(std::string(clv).c_str(), nullptr, 10));
    }
    if (cl > (std::size_t{1} << 20)) return false;
    req.body = buf.substr(head_end + 4);
    while (req.body.size() < cl) {
        const int n = ::recv(fd, tmp, static_cast<int>(sizeof(tmp)), 0);
        if (n <= 0) break;
        req.body.append(tmp, static_cast<std::size_t>(n));
    }
    if (req.body.size() > cl) req.body.resize(cl);
    return true;
}

void send_all(Socket fd, const std::string& data) {
    std::size_t off = 0;
    while (off < data.size()) {
        const int n = ::send(fd, data.data() + off, static_cast<int>(data.size() - off), 0);
        if (n <= 0) return;
        off += static_cast<std::size_t>(n);
    }
}

void send_response(Socket fd, int status, const char* reason, const std::string& origin,
                   bool cors_ok, const std::string& body) {
    std::string out = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n";
    out += "Content-Type: application/json\r\n";
    out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    out += "Connection: close\r\n";
    if (cors_ok && !origin.empty()) {
        out += "Access-Control-Allow-Origin: " + origin + "\r\n";
        out += "Access-Control-Allow-Headers: Content-Type, X-Token\r\n";
        out += "Access-Control-Allow-Methods: POST, OPTIONS\r\n";
        out += "Access-Control-Allow-Private-Network: true\r\n";
        out += "Vary: Origin\r\n";
    }
    out += "\r\n";
    out += body;
    send_all(fd, out);
}

struct ShellResult {
    int code = -1;
    std::string output;
};

ShellResult run_shell(const std::string& command) {
    ShellResult result;
    std::string full = command + " 2>&1";
#ifdef _WIN32
    FILE* pipe = _popen(full.c_str(), "rb");
#else
    FILE* pipe = popen(full.c_str(), "r");
#endif
    if (!pipe) {
        result.output = "failed to start shell";
        return result;
    }
    char buf[4096];
    std::string out;
    for (;;) {
        const std::size_t n = std::fread(buf, 1, sizeof(buf), pipe);
        if (n == 0) break;
        out.append(buf, n);
        if (out.size() > 262144) out.erase(0, out.size() - 262144);
    }
#ifdef _WIN32
    result.code = _pclose(pipe);
#else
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

ShellResult run_with_timeout(const std::string& command) {
    auto promise = std::make_shared<std::promise<ShellResult>>();
    std::future<ShellResult> fut = promise->get_future();
    std::thread worker([promise, command]() {
        try {
            promise->set_value(run_shell(command));
        } catch (...) {
            ShellResult r;
            r.output = "internal error";
            promise->set_value(std::move(r));
        }
    });
    worker.detach();
    if (fut.wait_for(std::chrono::seconds(k_timeout_s)) == std::future_status::ready) {
        return fut.get();
    }
    ShellResult r;
    r.code = -1;
    r.output = "Timeout 120 s";
    return r;
}

void handle_connection(Socket fd, std::string token, std::vector<std::string> origins) {
    Request req;
    if (!read_request(fd, req)) {
        close_socket(fd);
        return;
    }
    const std::string origin(req.header("origin"));
    const bool cors_ok = origin_allowed(origin, origins);

    if (req.method == "OPTIONS") {
        send_response(fd, 200, "OK", origin, cors_ok, "{}");
        close_socket(fd);
        return;
    }
    if (req.target != "/" && req.target != "/exec") {
        send_response(fd, 404, "Not Found", origin, cors_ok, "{\"error\":\"not found\"}");
        close_socket(fd);
        return;
    }
    if (req.method != "POST") {
        send_response(fd, 405, "Method Not Allowed", origin, cors_ok,
                      "{\"error\":\"method not allowed\"}");
        close_socket(fd);
        return;
    }
    if (!cors_ok) {
        std::cout << "[refuse] origine non autorisee : " << (origin.empty() ? "(absente)" : origin)
                  << std::endl;
        send_response(fd, 403, "Forbidden", origin, false, "{\"error\":\"origin not allowed\"}");
        close_socket(fd);
        return;
    }
    if (!secure_equals(req.header("x-token"), token)) {
        std::cout << "[refuse] jeton invalide" << std::endl;
        send_response(fd, 403, "Forbidden", origin, cors_ok, "{\"error\":\"invalid token\"}");
        close_socket(fd);
        return;
    }
    std::string command;
    {
        // Parsing non jetant (build MSVC sans /EHsc : une exception terminerait le processus).
        const Json body = Json::parse(req.body, nullptr, false);
        if (!body.is_discarded() && body.is_object() && body.contains("command") &&
            body["command"].is_string()) {
            command = body["command"].get<std::string>();
        }
    }
    if (command.empty() || command.size() > k_max_command) {
        send_response(fd, 400, "Bad Request", origin, cors_ok,
                      "{\"error\":\"missing string 'command'\"}");
        close_socket(fd);
        return;
    }
    std::cout << "> " << command << std::endl;
    const ShellResult r = run_with_timeout(command);
    Json j = Json::object();
    j["code"] = r.code;
    j["output"] = r.output;
    send_response(fd, 200, "OK", origin, cors_ok, j.dump());
    close_socket(fd);
}

struct Options {
    int port = k_default_port;
    std::vector<std::string> origins;
    std::string server;
    std::string cwd;
    bool open_browser = true;
    bool help = false;
};

void print_usage() {
    std::cout << "seppia-cowork-runner — pont de commandes local pour Seppia Cowork\n\n"
                 "Usage : seppia-cowork-runner --server http://IP_DU_SERVEUR:8003\n"
                 "  --server URL   origine autorisee + ouvre le navigateur sur l'UI avec le "
                 "jeton deja rempli\n"
                 "  --origin URL   origine UI autorisee (repetable)\n"
                 "  --port N       port local (defaut 8004)\n"
                 "  --cwd DOSSIER  dossier de travail des commandes (defaut : dossier courant)\n"
                 "  --no-open      ne pas ouvrir le navigateur\n";
}

bool parse_args(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        const auto need_value = [&]() -> std::string {
            if (i + 1 >= argc) return {};
            return std::string(argv[++i]);
        };
        if (a == "--port") {
            const std::string v = need_value();
            if (v.empty()) return false;
            o.port = std::atoi(v.c_str());
        } else if (a == "--origin" || a == "--server") {
            std::string v = need_value();
            if (v.empty()) return false;
            while (!v.empty() && v.back() == '/') v.pop_back();
            if (a == "--server") {
                o.server = v;
            } else {
                o.origins.push_back(v);
            }
        } else if (a == "--cwd") {
            o.cwd = need_value();
            if (o.cwd.empty()) return false;
        } else if (a == "--no-open") {
            o.open_browser = false;
        } else if (a == "--help" || a == "-h") {
            o.help = true;
        } else {
            std::cerr << "seppia-cowork-runner: argument inconnu: " << a << "\n";
            return false;
        }
    }
    if (o.port < 1 || o.port > 65535) return false;
    if (!o.server.empty()) o.origins.push_back(o.server);
    std::sort(o.origins.begin(), o.origins.end());
    o.origins.erase(std::unique(o.origins.begin(), o.origins.end()), o.origins.end());
    return true;
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
#endif
    Options opt;
    if (!parse_args(argc, argv, opt)) {
        print_usage();
        return 2;
    }
    if (opt.help) {
        print_usage();
        return 0;
    }
    if (!opt.cwd.empty()) {
        std::error_code ec;
        std::filesystem::current_path(std::filesystem::path(opt.cwd), ec);
        if (ec) {
            std::cerr << "dossier de travail invalide: " << opt.cwd << "\n";
            return 2;
        }
    }
    const std::string token = make_token();

#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "WSAStartup a echoue\n";
        return 1;
    }
#endif

    const Socket srv = ::socket(AF_INET, SOCK_STREAM, 0);
    if (srv == k_invalid_socket) {
        std::cerr << "impossible de creer le socket\n";
        return 1;
    }
    int yes = 1;
#ifdef _WIN32
    ::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes),
                 sizeof(yes));
#else
    ::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<unsigned short>(opt.port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::cerr << "impossible d'ecouter sur 127.0.0.1:" << opt.port
                  << " (port deja utilise ?)\n";
        return 1;
    }
    if (::listen(srv, 32) != 0) {
        std::cerr << "listen a echoue\n";
        return 1;
    }

    std::cout << "Jeton : " << token << "\n";
    std::cout << "Origines autorisees :";
    if (opt.origins.empty()) std::cout << " (aucune — utilisez --server ou --origin)";
    for (const std::string& o : opt.origins) std::cout << " " << o;
    std::cout << "\n";
    std::cout << "Dossier de travail : " << std::filesystem::current_path().string() << "\n";
    std::cout << "Pont local : http://127.0.0.1:" << opt.port << "/ (Ctrl+C pour arreter)"
              << std::endl;

    if (!opt.server.empty() && opt.open_browser) {
        const std::string url = opt.server + "/?cw_token=" + token;
#ifdef _WIN32
        ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#endif
        std::cout << "Ouverture du navigateur : " << url << std::endl;
    }

    for (;;) {
        sockaddr_in peer{};
        SockLen plen = static_cast<SockLen>(sizeof(peer));
        const Socket fd = ::accept(srv, reinterpret_cast<sockaddr*>(&peer), &plen);
        if (fd == k_invalid_socket) continue;
        std::thread(handle_connection, fd, token, opt.origins).detach();
    }
}
