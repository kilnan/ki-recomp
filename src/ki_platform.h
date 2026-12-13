// The few places where Windows differs from POSIX in the players' handling of
// files and of their own process.
#pragma once

#include <cstdio>
#include <string>
#ifdef _WIN32
#include <process.h>

#include <vector>
#endif

namespace ki {

// The characters that separate folders in a path.
#ifdef _WIN32
constexpr const char* kPathSeparators = "/\\";
#else
constexpr const char* kPathSeparators = "/";
#endif

// rename() that replaces an existing file: POSIX rename does, Windows' fails.
inline int replace_file(const std::string& from, const std::string& to) {
#ifdef _WIN32
    std::remove(to.c_str());
#endif
    return std::rename(from.c_str(), to.c_str());
}

#ifdef _WIN32
// execv for Windows: _execv joins the arguments with spaces and the new
// process splits them again, so each one is quoted the way the C runtime
// parses a command line. (The new process starts and this one ends.)
inline int exec_quoted(const char* path, char* const* argv) {
    std::vector<std::string> quoted;
    for (char* const* a = argv; *a; ++a) {
        std::string q = "\"";
        size_t backslashes = 0;
        for (const char* p = *a; *p; ++p) {
            if (*p == '\\') {
                ++backslashes;
            } else {
                if (*p == '"') q.append(backslashes + 1, '\\');  // those before a quote count double, plus one for it
                backslashes = 0;
            }
            q += *p;
        }
        q.append(backslashes, '\\');  // and so do those before the closing quote
        q += '"';
        quoted.push_back(q);
    }
    std::vector<const char*> args;
    for (const std::string& q : quoted) args.push_back(q.c_str());
    args.push_back(nullptr);
    return static_cast<int>(_execv(path, args.data()));
}
#endif

}  // namespace ki
