// desktop_input — synthese clavier/souris (Windows SendInput) partagee entre le
// serveur Seppia (POST /v1/cowork/input) et l'outil en ligne de commande seppia-input.

#include "tools/desktop_input.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <mutex>
#include <optional>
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
#include <timeapi.h>
#include <objidl.h>
namespace Gdiplus { using std::min; using std::max; }
#include <gdiplus.h>
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "ole32.lib")
#endif

namespace seppia::tools {

std::string desktop_input_usage() {
    return "seppia-input — clavier/souris pour l'agent Seppia\n\n"
           "  screen                           resolution ecran \"W H\"\n"
           "  pos                              position souris reelle \"X Y\"\n"
           "  apos                             position du curseur virtuel de l'agent \"X Y\"\n"
           "  state                            apos + pos + screen en un appel\n"
           "  move X Y                         serveur (input actif) : curseur virtuel, souris reelle intacte ; CLI : souris reelle\n"
           "  click X Y [left|right|middle] [n]\n"
           "  down [bouton] / up [bouton]\n"
           "  drag X1 Y1 X2 Y2 [ms]            trait droit (bouton gauche maintenu)\n"
           "  path X1 Y1 X2 Y2 ... [ms]        courbe libre : trait continu le long d'une polyligne (max 256 points)\n"
           "  circle CX CY R [ms]              trace un cercle (bouton gauche maintenu, lisse)\n"
           "  ellipse CX CY RX RY [ms]         trace une ellipse\n"
           "  scroll N [X Y]                   molette (N>0 = haut)\n"
           "  type TEXTE...                    tape du texte (unicode)\n"
           "  paste TEXTE...                   presse-papier + Ctrl+V\n"
           "  key COMBO                        tape une combinaison (down+up immediat)\n"
           "  press COMBO [ms]                 maintient la combinaison ms (defaut 25 ms)\n"
           "  keydown COMBO / keyup COMBO      maintien long (jeux), relache auto apres 15 s\n"
           "  wait MS                          attend MS millisecondes\n"
           "  seq ETAPE ; ETAPE ; ...          execute plusieurs etapes en un appel (max 12)\n"
           "  codes courts : 1=clic gauche 2=clic droit 3=double-clic 4=molette haut 5=bas\n"
           "                 6=Entree 7=Echap 8=Tab ; un nom de touche seul (r, space, w...) = tap\n";
}

std::vector<std::string> split_desktop_input_line(std::string_view line) {
    std::vector<std::string> out;
    std::string cur;
    bool in_quotes = false;
    bool has_token = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '"') {
            in_quotes = !in_quotes;
            has_token = true;
            continue;
        }
        if (!in_quotes && (c == ' ' || c == '\t' || c == '\r' || c == '\n')) {
            if (has_token) {
                out.push_back(cur);
                cur.clear();
                has_token = false;
            }
            continue;
        }
        cur.push_back(c);
        has_token = true;
    }
    if (has_token) out.push_back(cur);
    return out;
}

#ifndef _WIN32

bool desktop_input_supported() noexcept { return false; }

void desktop_input_set_active(bool) {}

DesktopInputResult run_desktop_input(const std::vector<std::string>&) {
    return DesktopInputResult{false, "desktop input is only supported on Windows\n"};
}

DesktopCapture desktop_capture_primary(int, int) {
    DesktopCapture out;
    out.error = "screen capture is only supported on Windows";
    return out;
}

#else

namespace {

// ---------------------------------------------------------------------------
// Curseur virtuel de l'agent : pointeur logique + overlay click-through.
// La souris reelle de l'utilisateur n'est jamais deplacee par move ; les clics
// empruntent le pointeur reel quelques millisecondes (input physique retenu par
// un hook bas niveau puis rejoue) et le restaurent ensuite.
// ---------------------------------------------------------------------------
constexpr int k_overlay_w = 26;
constexpr int k_overlay_h = 26;
constexpr int k_overlay_tip_x = 4;
constexpr int k_overlay_tip_y = 4;

std::recursive_mutex g_input_mu;
std::atomic<bool> g_timer_hi{false};  // resolution timer 1 ms pendant que l'input est actif
std::atomic<int> g_agent_x{0}, g_agent_y{0};
std::atomic<bool> g_agent_valid{false};

std::atomic<bool> g_hold_mouse{false};
std::atomic<int> g_ov_x{0}, g_ov_y{0};
std::atomic<HWND> g_ov_hwnd{nullptr};
bool g_ov_visible = false;
std::once_flag g_ov_once, g_hook_once;
HHOOK g_mouse_hook = nullptr;

struct QueuedMouse {
    DWORD msg = 0;
    DWORD data = 0;
};
std::mutex g_queue_mu;
std::vector<QueuedMouse> g_mouse_queue;

LRESULT CALLBACK overlay_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_APP + 1: {
            const int x = g_ov_x.load();
            const int y = g_ov_y.load();
            SetWindowPos(hwnd, HWND_TOPMOST, x - k_overlay_tip_x, y - k_overlay_tip_y, k_overlay_w,
                         k_overlay_h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_APP + 2:
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            return 0;
        case WM_APP + 3:
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc{0, 0, k_overlay_w, k_overlay_h};
            FillRect(dc, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            SetBkMode(dc, TRANSPARENT);
            POINT pts[] = {{4, 4}, {4, 20}, {8, 16}, {11, 23}, {14, 22}, {11, 15}, {17, 15}};
            HPEN white = CreatePen(PS_SOLID, 2, RGB(255, 255, 255));
            HBRUSH fill = CreateSolidBrush(RGB(255, 45, 85));
            HGDIOBJ old_pen = SelectObject(dc, white);
            HGDIOBJ old_brush = SelectObject(dc, fill);
            Polygon(dc, pts, 7);
            SelectObject(dc, old_pen);
            SelectObject(dc, old_brush);
            DeleteObject(white);
            DeleteObject(fill);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

void ensure_overlay_thread() {
    std::call_once(g_ov_once, [] {
        std::thread([] {
            WNDCLASSW wc{};
            wc.lpfnWndProc = overlay_wndproc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"SeppiaAgentCursor";
            RegisterClassW(&wc);
            HWND hwnd = CreateWindowExW(
                WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
                    WS_EX_TOPMOST,
                L"SeppiaAgentCursor", L"", WS_POPUP, 0, 0, k_overlay_w, k_overlay_h, nullptr,
                nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!hwnd) return;
            SetLayeredWindowAttributes(hwnd, RGB(0, 0, 0), 0, LWA_COLORKEY);
            g_ov_hwnd.store(hwnd);
            MSG msg;
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }).detach();
    });
    for (int i = 0; i < 200 && !g_ov_hwnd.load(); ++i) Sleep(5);
}

void set_agent_pos(int x, int y) {
    g_agent_x.store(x);
    g_agent_y.store(y);
    g_agent_valid.store(true);
    HWND hwnd = g_ov_hwnd.load();
    if (g_ov_visible && hwnd) {
        g_ov_x.store(x);
        g_ov_y.store(y);
        PostMessageW(hwnd, WM_APP + 1, 0, 0);
    }
}

void init_agent_pos_if_needed() {
    if (g_agent_valid.load()) return;
    POINT p{};
    GetCursorPos(&p);
    g_agent_x.store(p.x);
    g_agent_y.store(p.y);
    g_agent_valid.store(true);
}

LRESULT CALLBACK mouse_hook_proc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && g_hold_mouse.load(std::memory_order_acquire)) {
        const MSLLHOOKSTRUCT* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
        if (ms && (ms->flags & LLMHF_INJECTED) == 0) {
            const bool button_or_wheel =
                wp == WM_LBUTTONDOWN || wp == WM_LBUTTONUP || wp == WM_RBUTTONDOWN ||
                wp == WM_RBUTTONUP || wp == WM_MBUTTONDOWN || wp == WM_MBUTTONUP ||
                wp == WM_XBUTTONDOWN || wp == WM_XBUTTONUP || wp == WM_MOUSEWHEEL ||
                wp == WM_MOUSEHWHEEL;
            if (button_or_wheel) {
                std::lock_guard lk(g_queue_mu);
                g_mouse_queue.push_back(QueuedMouse{static_cast<DWORD>(wp), ms->mouseData});
            }
            return 1;  // avale l'evenement physique ; les evenements injectes passent
        }
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

void ensure_hook_thread() {
    std::call_once(g_hook_once, [] {
        std::thread([] {
            g_mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, mouse_hook_proc,
                                             GetModuleHandleW(nullptr), 0);
            MSG msg;
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }).detach();
    });
    for (int i = 0; i < 200 && !g_mouse_hook; ++i) Sleep(3);
}

void replay_queued_mouse() {
    std::vector<QueuedMouse> q;
    {
        std::lock_guard lk(g_queue_mu);
        q.swap(g_mouse_queue);
    }
    for (const QueuedMouse& e : q) {
        DWORD flags = 0;
        switch (e.msg) {
            case WM_LBUTTONDOWN: flags = MOUSEEVENTF_LEFTDOWN; break;
            case WM_LBUTTONUP: flags = MOUSEEVENTF_LEFTUP; break;
            case WM_RBUTTONDOWN: flags = MOUSEEVENTF_RIGHTDOWN; break;
            case WM_RBUTTONUP: flags = MOUSEEVENTF_RIGHTUP; break;
            case WM_MBUTTONDOWN: flags = MOUSEEVENTF_MIDDLEDOWN; break;
            case WM_MBUTTONUP: flags = MOUSEEVENTF_MIDDLEUP; break;
            case WM_XBUTTONDOWN: flags = MOUSEEVENTF_XDOWN; break;
            case WM_XBUTTONUP: flags = MOUSEEVENTF_XUP; break;
            case WM_MOUSEWHEEL: flags = MOUSEEVENTF_WHEEL; break;
            case WM_MOUSEHWHEEL: flags = MOUSEEVENTF_HWHEEL; break;
            default: continue;
        }
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = flags;
        if (flags == MOUSEEVENTF_WHEEL || flags == MOUSEEVENTF_HWHEEL || flags == MOUSEEVENTF_XDOWN ||
            flags == MOUSEEVENTF_XUP) {
            in.mi.mouseData = e.data;
        }
        SendInput(1, &in, sizeof(INPUT));
    }
}

// Emprunte le pointeur reel pour une action courte : retient les evenements
// physiques de l'utilisateur, puis restaure sa position et rejoue ses clics.
class MouseBorrow {
  public:
    MouseBorrow() {
        GetCursorPos(&saved_);
        g_hold_mouse.store(true, std::memory_order_release);
        Sleep(4);
        active_ = true;
    }
    MouseBorrow(const MouseBorrow&) = delete;
    MouseBorrow& operator=(const MouseBorrow&) = delete;
    ~MouseBorrow() { end(); }
    void end() {
        if (!active_) return;
        active_ = false;
        SetCursorPos(saved_.x, saved_.y);
        Sleep(4);
        g_hold_mouse.store(false, std::memory_order_release);
        Sleep(2);
        replay_queued_mouse();
    }

  private:
    POINT saved_{};
    bool active_ = false;
};

std::optional<MouseBorrow> g_borrow;
DWORD g_borrow_buttons = 0;  // boutons maintenus par down/up (flags *DOWN)
int g_borrow_gen = 0;        // generation du borrow pour le chien de garde
constexpr DWORD k_borrow_hold_timeout_ms = 15000;

std::wstring to_lower(std::wstring s) {
    for (wchar_t& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string wide_to_utf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                      nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr,
                        nullptr);
    return s;
}

bool parse_int(const std::wstring& s, int& out) {
    if (s.empty()) return false;
    wchar_t* end = nullptr;
    const long v = std::wcstol(s.c_str(), &end, 10);
    if (end == s.c_str() || *end != L'\0') return false;
    out = static_cast<int>(v);
    return true;
}

bool is_extended_key(WORD vk) {
    switch (vk) {
        case VK_LEFT:
        case VK_UP:
        case VK_RIGHT:
        case VK_DOWN:
        case VK_INSERT:
        case VK_DELETE:
        case VK_HOME:
        case VK_END:
        case VK_PRIOR:
        case VK_NEXT:
        case VK_RWIN:
        case VK_APPS:
        case VK_DIVIDE:
        case VK_NUMLOCK:
        case VK_SNAPSHOT:
        case VK_LWIN:
            return true;
        default:
            return false;
    }
}

INPUT key_event(WORD vk, bool down) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    const UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    DWORD flags = down ? 0 : KEYEVENTF_KEYUP;
    if (scan != 0) {
        in.ki.wScan = static_cast<WORD>(scan);
        flags |= KEYEVENTF_SCANCODE;
        if (is_extended_key(vk)) flags |= KEYEVENTF_EXTENDEDKEY;
    } else {
        in.ki.wVk = vk;
    }
    in.ki.dwFlags = flags;
    return in;
}

void send_events(const std::vector<INPUT>& events) {
    if (events.empty()) return;
    SendInput(static_cast<UINT>(events.size()), const_cast<INPUT*>(events.data()), sizeof(INPUT));
}

void mouse_event_flag(DWORD flags, DWORD data = 0) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = flags;
    in.mi.mouseData = data;
    SendInput(1, &in, sizeof(INPUT));
}

// Evenement de deplacement absolu (coordonnees ecran -> 0..65535).
INPUT mouse_abs_move_input(int x, int y) {
    const long long sw = std::max(1, GetSystemMetrics(SM_CXSCREEN) - 1);
    const long long sh = std::max(1, GetSystemMetrics(SM_CYSCREEN) - 1);
    const long long cx = std::clamp(static_cast<long long>(x), 0LL, sw);
    const long long cy = std::clamp(static_cast<long long>(y), 0LL, sh);
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = static_cast<LONG>((cx * 65535 + sw / 2) / sw);
    in.mi.dy = static_cast<LONG>((cy * 65535 + sh / 2) / sh);
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
    return in;
}

INPUT mouse_button_input(DWORD flags) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = flags;
    return in;
}

// Deplace le pointeur reel via un evenement injecte, avec verification de position.
void move_real_pointer(int x, int y) {
    const INPUT mv = mouse_abs_move_input(x, y);
    SendInput(1, const_cast<INPUT*>(&mv), sizeof(INPUT));
    POINT p{};
    for (int i = 0; i < 20; ++i) {
        GetCursorPos(&p);
        // Tolerance 1 px : l'arrondi des coordonnees absolues (0..65535) peut decaler d'un pixel.
        if (std::abs(p.x - x) <= 1 && std::abs(p.y - y) <= 1) return;
        if (i == 0) SetCursorPos(x, y);  // repli immediat si l'injection n'a pas pris
        Sleep(1);
    }
}

// Duree de maintien d'un clic (down -> up) : >= 1 frame a 60 Hz pour les jeux.
constexpr int k_click_hold_ms = 20;

DWORD button_flag(const std::wstring& name, bool down) {
    const std::wstring b = to_lower(name);
    if (b == L"right" || b == L"r") return down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
    if (b == L"middle" || b == L"m" || b == L"wheel") {
        return down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
    }
    return down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
}

void release_borrow_buttons() {
    if (g_borrow_buttons & MOUSEEVENTF_LEFTDOWN) mouse_event_flag(MOUSEEVENTF_LEFTUP);
    if (g_borrow_buttons & MOUSEEVENTF_RIGHTDOWN) mouse_event_flag(MOUSEEVENTF_RIGHTUP);
    if (g_borrow_buttons & MOUSEEVENTF_MIDDLEDOWN) mouse_event_flag(MOUSEEVENTF_MIDDLEUP);
    if (g_borrow_buttons & MOUSEEVENTF_XDOWN) mouse_event_flag(MOUSEEVENTF_XUP);
    g_borrow_buttons = 0;
}

bool lookup_key(const std::wstring& name, WORD& vk, bool& need_shift) {
    need_shift = false;
    const std::wstring n = to_lower(name);
    struct Named {
        const wchar_t* name;
        WORD vk;
    };
    static constexpr Named kNamed[] = {
        {L"enter", VK_RETURN},   {L"return", VK_RETURN},      {L"tab", VK_TAB},
        {L"space", VK_SPACE},    {L"esc", VK_ESCAPE},         {L"escape", VK_ESCAPE},
        {L"backspace", VK_BACK}, {L"back", VK_BACK},          {L"delete", VK_DELETE},
        {L"del", VK_DELETE},     {L"insert", VK_INSERT},      {L"ins", VK_INSERT},
        {L"home", VK_HOME},      {L"end", VK_END},            {L"pageup", VK_PRIOR},
        {L"pgup", VK_PRIOR},     {L"pagedown", VK_NEXT},      {L"pgdn", VK_NEXT},
        {L"up", VK_UP},          {L"down", VK_DOWN},          {L"left", VK_LEFT},
        {L"right", VK_RIGHT},    {L"ctrl", VK_CONTROL},       {L"control", VK_CONTROL},
        {L"shift", VK_SHIFT},    {L"alt", VK_MENU},           {L"win", VK_LWIN},
        {L"windows", VK_LWIN},   {L"capslock", VK_CAPITAL},   {L"numlock", VK_NUMLOCK},
        {L"scrolllock", VK_SCROLL}, {L"printscreen", VK_SNAPSHOT}, {L"pause", VK_PAUSE},
        {L"apps", VK_APPS},      {L"menu", VK_APPS},          {L"plus", VK_OEM_PLUS},
        {L"minus", VK_OEM_MINUS}, {L"comma", VK_OEM_COMMA},   {L"period", VK_OEM_PERIOD},
    };
    for (const Named& e : kNamed) {
        if (n == e.name) {
            vk = e.vk;
            return true;
        }
    }
    if (n.size() >= 2 && n.size() <= 3 && n[0] == L'f') {
        int num = 0;
        if (parse_int(n.substr(1), num) && num >= 1 && num <= 24) {
            vk = static_cast<WORD>(VK_F1 + num - 1);
            return true;
        }
    }
    if (n.size() == 1) {
        const SHORT r = VkKeyScanW(n[0]);
        if (r == -1) return false;
        vk = static_cast<WORD>(r & 0xFF);
        need_shift = (r & 0x100) != 0;
        return true;
    }
    return false;
}

std::vector<std::wstring> split_plus(const std::wstring& s) {
    std::vector<std::wstring> out;
    std::wstring cur;
    for (wchar_t c : s) {
        if (c == L'+') {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

bool resolve_key_combo(const std::wstring& combo, std::vector<WORD>& seq, std::string& err) {
    seq.clear();
    const std::vector<std::wstring> parts = split_plus(combo);
    if (parts.empty()) {
        err = "key: combo vide";
        return false;
    }
    std::vector<WORD> mods;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        const std::wstring m = to_lower(parts[i]);
        if (m == L"ctrl" || m == L"control") {
            mods.push_back(VK_CONTROL);
        } else if (m == L"shift") {
            mods.push_back(VK_SHIFT);
        } else if (m == L"alt") {
            mods.push_back(VK_MENU);
        } else if (m == L"win" || m == L"windows" || m == L"meta") {
            mods.push_back(VK_LWIN);
        } else {
            err = "key: modificateur inconnu '" + wide_to_utf8(m) + "'";
            return false;
        }
    }
    WORD vk = 0;
    bool need_shift = false;
    if (!lookup_key(parts.back(), vk, need_shift)) {
        err = "key: touche inconnue '" + wide_to_utf8(parts.back()) + "'";
        return false;
    }
    bool shift_in_mods = false;
    for (WORD m : mods) {
        if (m == VK_SHIFT) shift_in_mods = true;
    }
    for (WORD m : mods) seq.push_back(m);
    if (need_shift && !shift_in_mods) seq.push_back(VK_SHIFT);
    seq.push_back(vk);
    return true;
}

bool do_key(const std::wstring& combo, std::string& err) {
    std::vector<WORD> seq;
    if (!resolve_key_combo(combo, seq, err)) return false;
    std::vector<INPUT> events;
    for (WORD vk : seq) events.push_back(key_event(vk, true));
    for (auto it = seq.rbegin(); it != seq.rend(); ++it) events.push_back(key_event(*it, false));
    send_events(events);
    return true;
}

// Maintien court (jeux) : down, pause, up. N'ajoute aucune latence a key/type.
bool do_press(const std::wstring& combo, int ms, std::string& err) {
    std::vector<WORD> seq;
    if (!resolve_key_combo(combo, seq, err)) return false;
    std::vector<INPUT> down_events;
    for (WORD vk : seq) down_events.push_back(key_event(vk, true));
    send_events(down_events);
    Sleep(static_cast<DWORD>(std::clamp(ms, 0, 60000)));
    std::vector<INPUT> up_events;
    for (auto it = seq.rbegin(); it != seq.rend(); ++it) up_events.push_back(key_event(*it, false));
    send_events(up_events);
    return true;
}

// Touches maintenues par keydown/keyup (relachees par keyup, set_active(false) ou chien de garde).
struct HeldKey {
    std::wstring combo;
    std::vector<WORD> vks;
    int gen = 0;
};
std::vector<HeldKey> g_held_keys;
int g_key_gen = 0;
constexpr DWORD k_key_hold_timeout_ms = 15000;

void release_all_held_keys() {
    for (auto it = g_held_keys.rbegin(); it != g_held_keys.rend(); ++it) {
        std::vector<INPUT> up;
        for (auto v = it->vks.rbegin(); v != it->vks.rend(); ++v) up.push_back(key_event(*v, false));
        send_events(up);
    }
    g_held_keys.clear();
}

bool do_keydown(const std::wstring& combo, std::string& err) {
    std::vector<WORD> seq;
    if (!resolve_key_combo(combo, seq, err)) return false;
    const std::wstring key = to_lower(combo);
    for (const HeldKey& h : g_held_keys) {
        if (h.combo == key) return true;  // deja maintenue
    }
    std::vector<INPUT> down_events;
    for (WORD vk : seq) down_events.push_back(key_event(vk, true));
    send_events(down_events);
    HeldKey h;
    h.combo = key;
    h.vks = seq;
    h.gen = ++g_key_gen;
    const int gen = h.gen;
    g_held_keys.push_back(h);
    std::thread([gen] {
        Sleep(k_key_hold_timeout_ms);
        std::lock_guard lk(g_input_mu);
        for (auto it = g_held_keys.begin(); it != g_held_keys.end(); ++it) {
            if (it->gen == gen) {
                std::vector<INPUT> up;
                for (auto v = it->vks.rbegin(); v != it->vks.rend(); ++v) {
                    up.push_back(key_event(*v, false));
                }
                send_events(up);
                g_held_keys.erase(it);
                break;
            }
        }
    }).detach();
    return true;
}

bool do_keyup(const std::wstring& combo, std::string& err) {
    std::vector<WORD> seq;
    if (!resolve_key_combo(combo, seq, err)) return false;
    const std::wstring key = to_lower(combo);
    for (auto it = g_held_keys.begin(); it != g_held_keys.end(); ++it) {
        if (it->combo == key) {
            std::vector<INPUT> up;
            for (auto v = it->vks.rbegin(); v != it->vks.rend(); ++v) {
                up.push_back(key_event(*v, false));
            }
            send_events(up);
            g_held_keys.erase(it);
            return true;
        }
    }
    // Pas trouvee : relache quand meme la combinaison demandee.
    std::vector<INPUT> up;
    for (auto v = seq.rbegin(); v != seq.rend(); ++v) up.push_back(key_event(*v, false));
    send_events(up);
    return true;
}

void do_type(const std::wstring& text) {
    std::vector<INPUT> events;
    events.reserve(text.size() * 2);
    for (wchar_t c : text) {
        if (c == L'\n') {
            events.push_back(key_event(VK_RETURN, true));
            events.push_back(key_event(VK_RETURN, false));
        } else if (c == L'\t') {
            events.push_back(key_event(VK_TAB, true));
            events.push_back(key_event(VK_TAB, false));
        } else {
            INPUT down{};
            down.type = INPUT_KEYBOARD;
            down.ki.wScan = static_cast<WORD>(c);
            down.ki.dwFlags = KEYEVENTF_UNICODE;
            INPUT up = down;
            up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
            events.push_back(down);
            events.push_back(up);
        }
    }
    constexpr std::size_t kChunk = 200;
    for (std::size_t i = 0; i < events.size(); i += kChunk) {
        const std::size_t n = std::min(kChunk, events.size() - i);
        SendInput(static_cast<UINT>(n), events.data() + i, sizeof(INPUT));
        Sleep(1);
    }
}

bool set_clipboard(const std::wstring& text) {
    if (!OpenClipboard(nullptr)) return false;
    EmptyClipboard();
    const std::size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!h) {
        CloseClipboard();
        return false;
    }
    void* p = GlobalLock(h);
    if (!p) {
        GlobalFree(h);
        CloseClipboard();
        return false;
    }
    std::memcpy(p, text.c_str(), bytes);
    GlobalUnlock(h);
    SetClipboardData(CF_UNICODETEXT, h);
    CloseClipboard();
    return true;
}

bool do_paste(const std::wstring& text) {
    if (!set_clipboard(text)) return false;
    Sleep(30);
    const std::vector<INPUT> events = {
        key_event(VK_CONTROL, true), key_event(static_cast<WORD>('V'), true),
        key_event(static_cast<WORD>('V'), false), key_event(VK_CONTROL, false),
    };
    send_events(events);
    return true;
}

// Codes courts : 1 clic gauche, 2 clic droit, 3 double-clic, 4 molette haut, 5 molette bas,
// 6 Entree, 7 Echap, 8 Tab ; un nom de touche seul (r, space, w, f5...) = tap.
void expand_short_code(std::vector<std::wstring>& args) {
    if (args.size() != 1) return;
    const std::wstring tok = to_lower(args[0]);
    if (tok == L"1" || tok == L"2" || tok == L"3") {
        init_agent_pos_if_needed();
        const int ax = g_agent_x.load();
        const int ay = g_agent_y.load();
        args = {L"click", std::to_wstring(ax), std::to_wstring(ay),
                tok == L"2" ? L"right" : L"left", tok == L"3" ? L"2" : L"1"};
        return;
    }
    if (tok == L"4") {
        args = {L"scroll", L"1"};
        return;
    }
    if (tok == L"5") {
        args = {L"scroll", L"-1"};
        return;
    }
    if (tok == L"6") {
        args = {L"key", L"enter"};
        return;
    }
    if (tok == L"7") {
        args = {L"key", L"esc"};
        return;
    }
    if (tok == L"8") {
        args = {L"key", L"tab"};
        return;
    }
    WORD vk = 0;
    bool need_shift = false;
    if (lookup_key(tok, vk, need_shift)) args = {L"key", tok};
}

// Trace un trait continu (bouton gauche maintenu) le long d'une polyligne, en interpolant
// le long de la longueur (pas ~8 ms) pour que les applications de dessin enregistrent
// une courbe lisse (le drag simple, lui, ne fait qu'un segment droit).
void drag_stroke_path(const std::vector<std::pair<int, int>>& pts, int ms) {
    if (pts.size() < 2) return;
    ms = std::clamp(ms, 20, 60000);
    double total = 0.0;
    for (std::size_t i = 1; i < pts.size(); ++i) {
        total += std::hypot(static_cast<double>(pts[i].first - pts[i - 1].first),
                            static_cast<double>(pts[i].second - pts[i - 1].second));
    }
    if (total < 1.0) total = 1.0;
    const int steps = std::clamp(ms / 8, 2, 6000);
    const int x0 = pts.front().first, y0 = pts.front().second;
    set_agent_pos(x0, y0);
    {
        MouseBorrow borrow;
        move_real_pointer(x0, y0);
        {
            INPUT batch[2] = {mouse_abs_move_input(x0, y0),
                              mouse_button_input(MOUSEEVENTF_LEFTDOWN)};
            SendInput(2, batch, sizeof(INPUT));
        }
        Sleep(30);
        std::size_t seg = 1;
        double seg_start = 0.0;
        double seg_len = 1.0;
        for (int s = 1; s <= steps; ++s) {
            const double target = total * s / steps;
            while (seg < pts.size() - 1) {
                seg_len = std::hypot(static_cast<double>(pts[seg].first - pts[seg - 1].first),
                                     static_cast<double>(pts[seg].second - pts[seg - 1].second));
                if (target <= seg_start + seg_len + 1e-9) break;
                seg_start += seg_len;
                ++seg;
            }
            seg_len = std::hypot(static_cast<double>(pts[seg].first - pts[seg - 1].first),
                                 static_cast<double>(pts[seg].second - pts[seg - 1].second));
            const double t = seg_len > 1e-9 ? std::clamp((target - seg_start) / seg_len, 0.0, 1.0) : 1.0;
            const int nx = static_cast<int>(std::lround(pts[seg - 1].first + (pts[seg].first - pts[seg - 1].first) * t));
            const int ny = static_cast<int>(std::lround(pts[seg - 1].second + (pts[seg].second - pts[seg - 1].second) * t));
            set_agent_pos(nx, ny);
            const INPUT mv = mouse_abs_move_input(nx, ny);
            SendInput(1, const_cast<INPUT*>(&mv), sizeof(INPUT));
            Sleep(8);
        }
        Sleep(20);
        mouse_event_flag(MOUSEEVENTF_LEFTUP);
    }
    set_agent_pos(pts.back().first, pts.back().second);
}

std::vector<int> parse_ints_from(const std::vector<std::wstring>& args, std::size_t from) {
    std::vector<int> nums;
    for (std::size_t i = from; i < args.size(); ++i) {
        int v = 0;
        if (!parse_int(args[i], v)) return {};
        nums.push_back(v);
    }
    return nums;
}

}  // namespace

bool desktop_input_supported() noexcept { return true; }

void desktop_input_set_active(bool active) {
    std::lock_guard lk(g_input_mu);
    if (active) {
        // Sans cela, Sleep(1..4) est arrondi a ~15,6 ms et chaque clic coute ~70 ms.
        if (!g_timer_hi.exchange(true)) timeBeginPeriod(1);
        ensure_hook_thread();
        ensure_overlay_thread();
        init_agent_pos_if_needed();
        g_ov_visible = true;
        g_ov_x.store(g_agent_x.load());
        g_ov_y.store(g_agent_y.load());
        HWND hwnd = g_ov_hwnd.load();
        if (hwnd) {
            PostMessageW(hwnd, WM_APP + 2, 0, 0);
            PostMessageW(hwnd, WM_APP + 1, 0, 0);
        }
    } else {
        release_all_held_keys();
        if (g_borrow.has_value()) {
            release_borrow_buttons();
            g_borrow.reset();
        }
        g_borrow_buttons = 0;
        g_ov_visible = false;
        g_agent_valid.store(false);
        HWND hwnd = g_ov_hwnd.load();
        if (hwnd) PostMessageW(hwnd, WM_APP + 3, 0, 0);
        if (g_timer_hi.exchange(false)) timeEndPeriod(1);
    }
}

DesktopInputResult run_desktop_input(const std::vector<std::string>& raw_args) {
    std::vector<std::wstring> args;
    args.reserve(raw_args.size());
    for (const std::string& a : raw_args) args.emplace_back(utf8_to_wide(a));
    if (args.empty() || args[0] == L"help" || args[0] == L"--help" || args[0] == L"-h") {
        return DesktopInputResult{true, desktop_input_usage()};
    }
    std::wstring cmd = to_lower(args[0]);
    // Lecture d'etat sans verrou : ne bloque jamais derriere une sequence ou un maintien.
    if (cmd == L"screen") {
        return DesktopInputResult{
            true, std::to_string(GetSystemMetrics(SM_CXSCREEN)) + " " +
                      std::to_string(GetSystemMetrics(SM_CYSCREEN)) + "\n"};
    }
    if (cmd == L"pos") {
        POINT p{};
        GetCursorPos(&p);
        return DesktopInputResult{true, std::to_string(p.x) + " " + std::to_string(p.y) + "\n"};
    }
    if (cmd == L"apos") {
        init_agent_pos_if_needed();
        return DesktopInputResult{true, std::to_string(g_agent_x.load()) + " " +
                                            std::to_string(g_agent_y.load()) + "\n"};
    }
    if (cmd == L"state") {
        init_agent_pos_if_needed();
        POINT p{};
        GetCursorPos(&p);
        return DesktopInputResult{
            true,
            "apos " + std::to_string(g_agent_x.load()) + " " + std::to_string(g_agent_y.load()) +
                "\npos " + std::to_string(p.x) + " " + std::to_string(p.y) + "\nscreen " +
                std::to_string(GetSystemMetrics(SM_CXSCREEN)) + " " +
                std::to_string(GetSystemMetrics(SM_CYSCREEN)) + "\n"};
    }
    expand_short_code(args);
    cmd = to_lower(args[0]);
    std::lock_guard lk(g_input_mu);
    if (cmd == L"move") {
        int x = 0, y = 0;
        if (args.size() < 3 || !parse_int(args[1], x) || !parse_int(args[2], y)) {
            return DesktopInputResult{false, "move: attend X Y"};
        }
        if (g_ov_visible) {
            // Mode serveur : le curseur virtuel de l'agent bouge, la souris reelle reste intacte.
            set_agent_pos(x, y);
            // Pendant un down/up (bouton maintenu), on conduit aussi le pointeur emprunte.
            if (g_borrow.has_value()) {
                const INPUT mv = mouse_abs_move_input(x, y);
                SendInput(1, const_cast<INPUT*>(&mv), sizeof(INPUT));
            }
        } else {
            // CLI seppia-input.exe (pas d'overlay) : deplacement reel classique.
            move_real_pointer(x, y);
            set_agent_pos(x, y);
        }
        return DesktopInputResult{true, "ok\n"};
    }
    if (cmd == L"click") {
        int x = 0, y = 0;
        if (args.size() < 3 || !parse_int(args[1], x) || !parse_int(args[2], y)) {
            return DesktopInputResult{false, "click: attend X Y [left|right|middle] [n]"};
        }
        std::wstring button = L"left";
        int count = 1;
        if (args.size() > 3) {
            int tmp = 0;
            if (parse_int(args[3], tmp)) {
                count = tmp;
            } else {
                button = args[3];
                if (args.size() > 4) parse_int(args[4], count);
            }
        }
        count = std::clamp(count, 1, 10);
        set_agent_pos(x, y);
        {
            MouseBorrow borrow;
            move_real_pointer(x, y);
            const DWORD down = button_flag(button, true);
            const DWORD up = button_flag(button, false);
            for (int i = 0; i < count; ++i) {
                // Move absolu + down dans le meme SendInput : ordre garanti, pas de settle fixe.
                INPUT batch[2] = {mouse_abs_move_input(x, y), mouse_button_input(down)};
                SendInput(2, batch, sizeof(INPUT));
                Sleep(k_click_hold_ms);
                mouse_event_flag(up);
                if (i + 1 < count) Sleep(70);
            }
        }
        return DesktopInputResult{true, "ok\n"};
    }
    if (cmd == L"down" || cmd == L"up") {
        const std::wstring button = args.size() > 1 ? args[1] : L"left";
        const DWORD down_flag = button_flag(button, true);
        const DWORD up_flag = button_flag(button, false);
        init_agent_pos_if_needed();
        if (cmd == L"down") {
            if (!g_borrow.has_value()) {
                g_borrow.emplace();
                ++g_borrow_gen;
                g_borrow_buttons = 0;
                const int gen = g_borrow_gen;
                // Chien de garde : si l'agent oublie 'up', on relache le bouton et le pointeur.
                std::thread([gen] {
                    Sleep(k_borrow_hold_timeout_ms);
                    std::lock_guard lk(g_input_mu);
                    if (g_borrow.has_value() && g_borrow_gen == gen) {
                        release_borrow_buttons();
                        g_borrow.reset();
                    }
                }).detach();
            }
            g_borrow_buttons |= down_flag;
            INPUT batch[2] = {mouse_abs_move_input(g_agent_x.load(), g_agent_y.load()),
                              mouse_button_input(down_flag)};
            SendInput(2, batch, sizeof(INPUT));
        } else {
            INPUT batch[2] = {mouse_abs_move_input(g_agent_x.load(), g_agent_y.load()),
                              mouse_button_input(up_flag)};
            SendInput(2, batch, sizeof(INPUT));
            g_borrow_buttons &= ~down_flag;
            if (g_borrow.has_value() && g_borrow_buttons == 0) g_borrow.reset();
            if (!g_borrow.has_value()) g_borrow_buttons = 0;
        }
        return DesktopInputResult{true, "ok\n"};
    }
    if (cmd == L"drag") {
        int x1 = 0, y1 = 0, x2 = 0, y2 = 0, ms = 400;
        if (args.size() < 5 || !parse_int(args[1], x1) || !parse_int(args[2], y1) ||
            !parse_int(args[3], x2) || !parse_int(args[4], y2)) {
            return DesktopInputResult{false, "drag: attend X1 Y1 X2 Y2 [ms]"};
        }
        if (args.size() > 5) parse_int(args[5], ms);
        ms = std::clamp(ms, 20, 10000);
        set_agent_pos(x1, y1);
        {
            MouseBorrow borrow;
            move_real_pointer(x1, y1);
            {
                INPUT batch[2] = {mouse_abs_move_input(x1, y1),
                                  mouse_button_input(MOUSEEVENTF_LEFTDOWN)};
                SendInput(2, batch, sizeof(INPUT));
            }
            Sleep(30);
            const int steps = std::max(1, ms / 10);
            for (int i = 1; i <= steps; ++i) {
                const int nx = x1 + (x2 - x1) * i / steps;
                const int ny = y1 + (y2 - y1) * i / steps;
                set_agent_pos(nx, ny);
                const INPUT mv = mouse_abs_move_input(nx, ny);
                SendInput(1, const_cast<INPUT*>(&mv), sizeof(INPUT));
                Sleep(10);
            }
            Sleep(20);
            mouse_event_flag(MOUSEEVENTF_LEFTUP);
        }
        set_agent_pos(x2, y2);
        return DesktopInputResult{true, "ok\n"};
    }
    if (cmd == L"path" || cmd == L"stroke") {
        // path X1 Y1 X2 Y2 ... [ms] : trait continu le long d'une polyligne (courbe libre).
        // Si le nombre d'entiers est impair, le dernier est la duree en ms.
        const std::vector<std::wstring> rest(args.begin() + 1, args.end());
        std::vector<int> nums = parse_ints_from(args, 1);
        if (nums.empty() || nums.size() != rest.size()) {
            return DesktopInputResult{false, "path: attend X1 Y1 X2 Y2 ... [ms] (entiers)"};
        }
        int ms = -1;
        if ((nums.size() % 2) == 1 && nums.size() >= 5) {
            ms = nums.back();
            nums.pop_back();
        }
        if (nums.size() < 4 || (nums.size() % 2) != 0) {
            return DesktopInputResult{false, "path: attend au moins 2 points X1 Y1 X2 Y2 ... [ms]"};
        }
        std::vector<std::pair<int, int>> pts;
        pts.reserve(nums.size() / 2);
        for (std::size_t i = 0; i + 1 < nums.size(); i += 2) pts.emplace_back(nums[i], nums[i + 1]);
        if (pts.size() > 256) pts.resize(256);
        if (ms < 0) {
            double len = 0.0;
            for (std::size_t i = 1; i < pts.size(); ++i) {
                len += std::hypot(static_cast<double>(pts[i].first - pts[i - 1].first),
                                  static_cast<double>(pts[i].second - pts[i - 1].second));
            }
            ms = std::clamp(static_cast<int>(std::lround(len * 0.6)), 100, 10000);
        }
        drag_stroke_path(pts, ms);
        return DesktopInputResult{true, "ok\n"};
    }
    if (cmd == L"circle" || cmd == L"ellipse") {
        // circle CX CY R [ms]  |  ellipse CX CY RX RY [ms] : trace lisse au bouton gauche.
        const std::vector<std::wstring> rest(args.begin() + 1, args.end());
        std::vector<int> nums = parse_ints_from(args, 1);
        if (nums.empty() || nums.size() != rest.size()) {
            return DesktopInputResult{false, (cmd == L"circle" ? "circle: attend CX CY R [ms]" : "ellipse: attend CX CY RX RY [ms]")};
        }
        int cx = 0, cy = 0, rx = 0, ry = 0, ms = -1;
        if (cmd == L"circle") {
            if (nums.size() < 3) return DesktopInputResult{false, "circle: attend CX CY R [ms]"};
            cx = nums[0]; cy = nums[1]; rx = ry = nums[2];
            if (nums.size() >= 4) ms = nums[3];
        } else {
            if (nums.size() < 4) return DesktopInputResult{false, "ellipse: attend CX CY RX RY [ms]"};
            cx = nums[0]; cy = nums[1]; rx = nums[2]; ry = nums[3];
            if (nums.size() >= 5) ms = nums[4];
        }
        rx = std::max(1, std::abs(rx));
        ry = std::max(1, std::abs(ry));
        constexpr double kPi = 3.14159265358979323846;
        if (ms < 0) {
            const double circ = kPi * (rx + ry);
            ms = std::clamp(static_cast<int>(std::lround(circ * 0.55)), 250, 8000);
        }
        const int n = std::clamp(ms / 8, 24, 1400);
        std::vector<std::pair<int, int>> pts;
        pts.reserve(static_cast<std::size_t>(n) + 1);
        for (int i = 0; i <= n; ++i) {
            const double a = 2.0 * kPi * i / n;
            pts.emplace_back(cx + static_cast<int>(std::lround(rx * std::cos(a))),
                             cy + static_cast<int>(std::lround(ry * std::sin(a))));
        }
        drag_stroke_path(pts, ms);
        return DesktopInputResult{true, "ok\n"};
    }
    if (cmd == L"scroll") {
        int notches = 0;
        if (args.size() < 2 || !parse_int(args[1], notches)) {
            return DesktopInputResult{false, "scroll: attend N [X Y]"};
        }
        if (args.size() >= 4) {
            int x = 0, y = 0;
            if (parse_int(args[2], x) && parse_int(args[3], y)) set_agent_pos(x, y);
        }
        init_agent_pos_if_needed();
        const int dir = notches >= 0 ? 120 : -120;
        const int count = std::min(std::abs(notches), 50);
        {
            MouseBorrow borrow;
            const int ax = g_agent_x.load();
            const int ay = g_agent_y.load();
            for (int i = 0; i < count; ++i) {
                if (i == 0) {
                    INPUT batch[2] = {mouse_abs_move_input(ax, ay),
                                      mouse_button_input(MOUSEEVENTF_WHEEL)};
                    batch[1].mi.mouseData = static_cast<DWORD>(static_cast<LONG>(dir));
                    SendInput(2, batch, sizeof(INPUT));
                } else {
                    mouse_event_flag(MOUSEEVENTF_WHEEL,
                                     static_cast<DWORD>(static_cast<LONG>(dir)));
                }
                Sleep(20);
            }
        }
        return DesktopInputResult{true, "ok\n"};
    }
    if (cmd == L"type" || cmd == L"paste") {
        if (args.size() < 2) {
            return DesktopInputResult{false, wide_to_utf8(cmd) + ": attend du texte"};
        }
        std::wstring text;
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (i > 1) text.push_back(L' ');
            text += args[i];
        }
        if (cmd == L"type") {
            do_type(text);
            return DesktopInputResult{true, "ok\n"};
        }
        if (!do_paste(text)) {
            return DesktopInputResult{false, "paste: impossible d'ecrire le presse-papier"};
        }
        return DesktopInputResult{true, "ok\n"};
    }
    if (cmd == L"key") {
        if (args.size() < 2) {
            return DesktopInputResult{false, "key: attend une combinaison (ex: ctrl+s)"};
        }
        std::string err;
        if (!do_key(args[1], err)) return DesktopInputResult{false, err};
        return DesktopInputResult{true, "ok\n"};
    }
    if (cmd == L"press") {
        if (args.size() < 2) {
            return DesktopInputResult{false, "press: attend COMBO [ms]"};
        }
        int ms = 25;
        if (args.size() > 2) {
            int tmp = 0;
            if (parse_int(args[2], tmp)) ms = tmp;
        }
        std::string err;
        if (!do_press(args[1], ms, err)) return DesktopInputResult{false, err};
        return DesktopInputResult{true, "ok\n"};
    }
    if (cmd == L"keydown" || cmd == L"keyup") {
        if (args.size() < 2) {
            return DesktopInputResult{false, wide_to_utf8(cmd) + ": attend COMBO"};
        }
        std::string err;
        const bool ok = cmd == L"keydown" ? do_keydown(args[1], err) : do_keyup(args[1], err);
        if (!ok) return DesktopInputResult{false, err};
        return DesktopInputResult{true, "ok\n"};
    }
    if (cmd == L"wait") {
        int ms = 0;
        if (args.size() < 2 || !parse_int(args[1], ms)) {
            return DesktopInputResult{false, "wait: attend MS"};
        }
        Sleep(static_cast<DWORD>(std::clamp(ms, 0, 60000)));
        return DesktopInputResult{true, "ok\n"};
    }
    if (cmd == L"seq") {
        // Etapes separees par ';' (token), executees sous un seul verrou avec une seule timeline.
        std::vector<std::vector<std::wstring>> steps(1);
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i] == L";") {
                if (!steps.back().empty()) steps.push_back({});
            } else {
                steps.back().push_back(args[i]);
            }
        }
        if (steps.back().empty()) steps.pop_back();
        if (steps.empty()) return DesktopInputResult{false, "seq: aucune etape"};
        if (steps.size() > 12) return DesktopInputResult{false, "seq: 12 etapes maximum"};
        int idx = 0;
        for (const std::vector<std::wstring>& step : steps) {
            ++idx;
            if (to_lower(step[0]) == L"seq") {
                return DesktopInputResult{false, "seq: imbrication interdite"};
            }
            std::vector<std::string> sub;
            sub.reserve(step.size());
            for (const std::wstring& w : step) sub.push_back(wide_to_utf8(w));
            const DesktopInputResult r = run_desktop_input(sub);
            if (!r.ok) {
                return DesktopInputResult{false, "seq etape " + std::to_string(idx) + ": " + r.output};
            }
        }
        return DesktopInputResult{true, "ok\n"};
    }
    return DesktopInputResult{false, "commande inconnue: " + wide_to_utf8(cmd)};
}

DesktopCapture desktop_capture_primary(int max_width, int quality) {
    DesktopCapture out;
    const int sw = GetSystemMetrics(SM_CXSCREEN);
    const int sh = GetSystemMetrics(SM_CYSCREEN);
    if (sw <= 0 || sh <= 0) {
        out.error = "ecran primaire introuvable";
        return out;
    }
    int dw = sw, dh = sh;
    if (max_width > 0 && max_width < sw) {
        dw = max_width & ~1;
        dh = static_cast<int>((static_cast<long long>(sh) * dw + sw / 2) / sw);
    }
    dw = std::max(2, dw & ~1);
    dh = std::max(2, dh & ~1);

    HDC screen = GetDC(nullptr);
    if (!screen) {
        out.error = "GetDC a echoue";
        return out;
    }
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = sw;
    bmi.bmiHeader.biHeight = -sh;  // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    HDC src_dc = CreateCompatibleDC(screen);
    void* src_bits = nullptr;
    HBITMAP src_bmp = src_dc ? CreateDIBSection(src_dc, &bmi, DIB_RGB_COLORS, &src_bits, nullptr, 0) : nullptr;
    HGDIOBJ old_src = (src_dc && src_bmp) ? SelectObject(src_dc, src_bmp) : nullptr;
    bool blt_ok = false;
    if (src_dc && src_bmp && old_src) {
        blt_ok = BitBlt(src_dc, 0, 0, sw, sh, screen, 0, 0, SRCCOPY | CAPTUREBLT) != 0;
        if (!blt_ok) blt_ok = BitBlt(src_dc, 0, 0, sw, sh, screen, 0, 0, SRCCOPY) != 0;
    }

    HDC dst_dc = CreateCompatibleDC(screen);
    BITMAPINFO dbi = bmi;
    dbi.bmiHeader.biWidth = dw;
    dbi.bmiHeader.biHeight = -dh;
    void* dst_bits = nullptr;
    HBITMAP dst_bmp = dst_dc ? CreateDIBSection(dst_dc, &dbi, DIB_RGB_COLORS, &dst_bits, nullptr, 0) : nullptr;
    HGDIOBJ old_dst = (dst_dc && dst_bmp) ? SelectObject(dst_dc, dst_bmp) : nullptr;
    bool dst_ok = false;
    if (dst_dc && dst_bmp && old_dst && blt_ok) {
        if (dw == sw && dh == sh) {
            dst_ok = BitBlt(dst_dc, 0, 0, dw, dh, src_dc, 0, 0, SRCCOPY) != 0;
        } else {
            SetStretchBltMode(dst_dc, HALFTONE);
            SetBrushOrgEx(dst_dc, 0, 0, nullptr);
            dst_ok = StretchBlt(dst_dc, 0, 0, dw, dh, src_dc, 0, 0, sw, sh, SRCCOPY) != 0;
        }
    }

    if (blt_ok && dst_ok && dst_bmp) {
        static std::mutex gdip_mu;
        static ULONG_PTR gdip_tok = 0;
        static CLSID jpeg_clsid{};
        static bool jpeg_found = false;
        std::lock_guard<std::mutex> lock(gdip_mu);
        if (!gdip_tok) {
            Gdiplus::GdiplusStartupInput si;
            if (Gdiplus::GdiplusStartup(&gdip_tok, &si, nullptr) != Gdiplus::Ok) gdip_tok = 0;
        }
        if (gdip_tok && !jpeg_found) {
            UINT num = 0, size = 0;
            Gdiplus::GetImageEncodersSize(&num, &size);
            if (size) {
                std::vector<std::uint8_t> buf(size);
                auto* enc = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buf.data());
                if (Gdiplus::GetImageEncoders(num, size, enc) == Gdiplus::Ok) {
                    for (UINT i = 0; i < num; ++i) {
                        if (enc[i].MimeType && std::wcscmp(enc[i].MimeType, L"image/jpeg") == 0) {
                            jpeg_clsid = enc[i].Clsid;
                            jpeg_found = true;
                            break;
                        }
                    }
                }
            }
        }
        if (gdip_tok && jpeg_found) {
            Gdiplus::Bitmap bmp(dst_bmp, nullptr);
            if (bmp.GetLastStatus() == Gdiplus::Ok) {
                IStream* stream = nullptr;
                if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) && stream) {
                    Gdiplus::EncoderParameters params{};
                    ULONG q = static_cast<ULONG>(std::clamp(quality, 30, 95));
                    params.Count = 1;
                    params.Parameter[0].Guid = Gdiplus::EncoderQuality;
                    params.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
                    params.Parameter[0].NumberOfValues = 1;
                    params.Parameter[0].Value = &q;
                    if (bmp.Save(stream, &jpeg_clsid, &params) == Gdiplus::Ok) {
                        LARGE_INTEGER zero{};
                        ULARGE_INTEGER end{};
                        if (SUCCEEDED(stream->Seek(zero, STREAM_SEEK_END, &end)) && end.QuadPart > 0) {
                            const auto n = static_cast<std::size_t>(end.QuadPart);
                            out.jpeg.resize(n);
                            stream->Seek(zero, STREAM_SEEK_SET, nullptr);
                            ULONG got = 0;
                            if (SUCCEEDED(stream->Read(out.jpeg.data(), static_cast<ULONG>(n), &got)) && got == n) {
                                out.ok = true;
                                out.width = dw;
                                out.height = dh;
                            } else {
                                out.jpeg.clear();
                                out.error = "lecture JPEG echouee";
                            }
                        } else {
                            out.error = "taille JPEG inconnue";
                        }
                    } else {
                        out.error = "encodage JPEG echoue";
                    }
                    stream->Release();
                } else {
                    out.error = "flux memoire indisponible";
                }
            } else {
                out.error = "bitmap GDI+ invalide";
            }
        } else {
            out.error = "encodeur JPEG GDI+ introuvable";
        }
    } else {
        out.error = blt_ok ? "capture ecran impossible" : "BitBlt a echoue";
    }

    if (dst_dc && old_dst) SelectObject(dst_dc, old_dst);
    if (dst_bmp) DeleteObject(dst_bmp);
    if (dst_dc) DeleteDC(dst_dc);
    if (src_dc && old_src) SelectObject(src_dc, old_src);
    if (src_bmp) DeleteObject(src_bmp);
    if (src_dc) DeleteDC(src_dc);
    ReleaseDC(nullptr, screen);
    return out;
}

#endif

}  // namespace seppia::tools
