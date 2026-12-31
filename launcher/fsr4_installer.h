#pragma once

#include <atomic>
#include <functional>
#include <string>

namespace fsr4 {

using ProgressFn = std::function<void(float progress01, const std::wstring& status)>;

struct InstallResult {
    bool ok = false;
    std::wstring error;
    int filesWritten = 0;
};

bool IsFsr4Installed(const std::wstring& dir);
bool IsFsr4LiteInstalled(const std::wstring& dir);

InstallResult InstallFsr4Lite(const std::wstring& outDir,
                              const ProgressFn& onProgress,
                              const std::atomic<bool>* cancelFlag = nullptr);

InstallResult InstallFsr4V07(const std::wstring& outDir,
                             const ProgressFn& onProgress,
                             const std::atomic<bool>* cancelFlag = nullptr);

} // namespace fsr4
