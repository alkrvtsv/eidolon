#pragma once

#include <windows.h>
#include <chrono>
#include <fstream>
#include <string>

inline std::string OpenPerformanceLog(std::ofstream& file, const char* prefix) {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    const auto base = std::string(prefix) + "_" + std::to_string(stamp) + "_";
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        const auto path = base + std::to_string(attempt) + ".csv";
        const HANDLE handle = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_FILE_EXISTS) continue;
            return {};
        }
        CloseHandle(handle);
        file.open(path, std::ios::app);
        return file.is_open() ? path : std::string{};
    }
    return {};
}
