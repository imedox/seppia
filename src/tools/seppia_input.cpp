// seppia-input — outil en ligne de commande (facultatif) pour piloter souris/clavier.
// Le serveur Seppia integre la meme fonctionnalite : POST /v1/cowork/input
// (bouton "Enable input ON/OFF" dans l'UI web). Ce binaire reste utile pour
// tester/depanner ou pour un usage script.

#include "tools/desktop_input.h"

#include <cstdio>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    std::vector<std::string> args;
    args.reserve(argc > 1 ? static_cast<std::size_t>(argc - 1) : 0);
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    if (args.empty()) {
        std::fputs(seppia::tools::desktop_input_usage().c_str(), stdout);
        return 2;
    }
    const seppia::tools::DesktopInputResult r = seppia::tools::run_desktop_input(args);
    if (!r.output.empty()) {
        if (r.ok) {
            std::fputs(r.output.c_str(), stdout);
        } else {
            std::fputs((r.output + "\n").c_str(), stderr);
        }
    }
    return r.ok ? 0 : 1;
}
