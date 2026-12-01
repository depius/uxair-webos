#pragma once

#include "small_state_file.h"
#include <cstring>
#include <set>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

constexpr size_t kMaxPairingKeys = 64;

inline bool valid_pairing_key(const char* key) {
    return key && strnlen(key, 45) == 44 &&
        std::strspn(key, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") == 44;
}

inline bool load_pairing_keys(const std::string& path, std::set<std::string>& keys) {
    char bytes[kMaxPairingKeys * 46 + 1];
    size_t count = 0;
    const SmallStateRead result = read_small_state_file(path, bytes, count);
    if (result == SmallStateRead::Failed) return false;
    std::set<std::string> loaded;
    if (result == SmallStateRead::Loaded) {
        std::istringstream input(std::string(bytes, count));
        std::string line;
        while (std::getline(input, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.size() == 44 && valid_pairing_key(line.c_str())) loaded.insert(line);
            if (loaded.size() > kMaxPairingKeys) return false;
        }
    }
    keys.swap(loaded);
    return true;
}

// Persist a snapshot prepared by the caller. This can take time on webOS flash
// storage, so callers must not hold locks used by the UI while invoking it.
inline bool write_pairing_keys_atomic(const std::string& path,
                                      const std::vector<std::string>& keys) {
    const std::string temporary = path + ".tmp";
    FILE *file = fopen(temporary.c_str(), "w");
    if (!file) return false;

    bool ok = true;
    for (const auto& key : keys) {
        if (fprintf(file, "%s\n", key.c_str()) < 0) ok = false;
    }
    if (fflush(file) != 0 || fsync(fileno(file)) != 0) ok = false;
    if (fclose(file) != 0) ok = false;
    if (ok && rename(temporary.c_str(), path.c_str()) == 0) return true;
    unlink(temporary.c_str());
    return false;
}
