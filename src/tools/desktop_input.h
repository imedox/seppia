#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace seppia::tools {

struct DesktopInputResult {
    bool ok = true;
    std::string output;
};

// True on platforms where mouse/keyboard synthesis is implemented (Windows).
bool desktop_input_supported() noexcept;

// Enables/disables the agent virtual cursor: a click-through overlay arrow on screen
// plus a logical pointer decoupled from the user's real mouse (clicks borrow the real
// pointer for a few milliseconds, holding/replaying the user's input meanwhile).
void desktop_input_set_active(bool active);

// Splits a command line into argv-style tokens (supports "double quotes").
std::vector<std::string> split_desktop_input_line(std::string_view line);

// Executes one desktop input action, argv style:
//   screen | pos | move X Y | click X Y [left|right|middle] [n] | down [btn] |
//   up [btn] | drag X1 Y1 X2 Y2 [ms] | scroll N [X Y] | type TEXT... |
//   paste TEXT... | key COMBO | wait MS
DesktopInputResult run_desktop_input(const std::vector<std::string>& args);

std::string desktop_input_usage();

// Capture de l'ecran PRIMAIRE (celui que pilote l'input : GetSystemMetrics SM_CXSCREEN/SM_CYSCREEN)
// encodee en JPEG (Windows GDI + GDI+). max_width <= 0 : taille native.
// Utilisee par GET /v1/cowork/screen pour le Stream Desktop (toujours l'ecran principal,
// independamment du choix du navigateur en multi-ecrans).
struct DesktopCapture {
    bool ok = false;
    int width = 0;
    int height = 0;
    std::string jpeg;
    std::string error;
};

DesktopCapture desktop_capture_primary(int max_width = 1280, int quality = 80);

}  // namespace seppia::tools
