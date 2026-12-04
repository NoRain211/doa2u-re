// SPDX-License-Identifier: GPL-3.0-or-later
/* Small environment-flag helper shared by timing and presenter code without
   pulling presenter headers into timing translation units. */
#ifndef DOA2U_RECOMP_D3D_ENV_H
#define DOA2U_RECOMP_D3D_ENV_H

#include <cstddef>
#include <cstdlib>

inline bool recompD3dEnvFlag(const char *name, bool default_value = false)
{
    const char *value = std::getenv(name);
    if (value == nullptr || value[0] == '\0') return default_value;
    const auto ieq = [value](const char *other) {
        for (size_t i = 0u;; ++i) {
            unsigned char a = static_cast<unsigned char>(value[i]);
            unsigned char b = static_cast<unsigned char>(other[i]);
            if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a + ('a' - 'A'));
            if (a != b) return false;
            if (a == '\0') return true;
        }
    };
    if (ieq("0") || ieq("false") || ieq("off") || ieq("no")) return false;
    if (ieq("1") || ieq("true") || ieq("on") || ieq("yes")) return true;
    return default_value;
}

#endif
