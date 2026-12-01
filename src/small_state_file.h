#pragma once

#include <cerrno>
#include <cstdio>
#include <string>

enum class SmallStateRead { Loaded, Missing, Failed };

// Reserve one extra byte so a file that exactly fills its format budget is
// distinguishable from a truncated read. Only complete snapshots are parsed.
template <size_t N>
SmallStateRead read_small_state_file(const std::string& path, char (&bytes)[N], size_t& count) {
    FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return errno == ENOENT ? SmallStateRead::Missing : SmallStateRead::Failed;
    count = std::fread(bytes, 1, N, file);
    const bool complete = count < N && std::feof(file) && !std::ferror(file);
    const bool closed = std::fclose(file) == 0;
    return complete && closed ? SmallStateRead::Loaded : SmallStateRead::Failed;
}
