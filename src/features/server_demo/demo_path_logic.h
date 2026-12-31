#pragma once

// Pure helpers for svdemo_demomap name/path resolution (host-testable).

#include <cstddef>
#include <string>

namespace svdemo {

// A server-console argument with a slash, backslash or drive colon is a
// filesystem path rather than a name in the configured demo directory.
inline bool HasExplicitPath(const std::string& s) {
    return s.find('/') != std::string::npos ||
           s.find('\\') != std::string::npos ||
           s.find(':') != std::string::npos;
}

inline bool EndsWithSbd(const std::string& s) {
    if (s.size() < 4)
        return false;
    const std::size_t n = s.size();
    return s[n - 4] == '.' &&
           (s[n - 3] == 's' || s[n - 3] == 'S') &&
           (s[n - 2] == 'b' || s[n - 2] == 'B') &&
           (s[n - 1] == 'd' || s[n - 1] == 'D');
}

// Filename stem for display/base-name use, without any directory or .sbd.
inline std::string DemoStem(const std::string& path) {
    const std::size_t sep = path.find_last_of("/\\");
    std::string name = sep == std::string::npos ? path : path.substr(sep + 1);
    if (EndsWithSbd(name))
        name.resize(name.size() - 4);
    return name;
}

// The selected path is persisted through `set _sofbuddy_svdemo_playing
// "<value>"`, so reject bytes that cannot be quoted safely.
inline bool IsSafePlayingRef(const std::string& s) {
    if (s.empty())
        return false;
    for (char c : s) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7f || c == '"')
            return false;
    }
    return true;
}

}  // namespace svdemo
