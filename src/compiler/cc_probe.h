// #5559: one host C compiler, probed on --emit-c, --emit-binary, and
// `aura doctor`. Ordinary evaluation does not call this.
#ifndef AURA_COMPILER_CC_PROBE_H
#define AURA_COMPILER_CC_PROBE_H

#include <string>
#include <vector>

struct AuraCcProbe {
    bool found = false;
    std::string path;
    std::string version;
    std::string triple;
    bool c17 = false;
    bool builtin_overflow = false;
    bool musttail = false;
    // Absolute argv0, plus any extra tokens from $CC (for example ccache).
    std::vector<std::string> argv;
};

[[nodiscard]] const AuraCcProbe& aura_cc_probe();
[[nodiscard]] std::string aura_cc_probe_macros();
[[nodiscard]] const char* aura_cc_missing_message() noexcept;

#endif
