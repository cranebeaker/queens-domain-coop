#include "qdcoop/core/Util.h"

#include <Windows.h>
#include <shellapi.h>

#include <chrono>
#include <utility>

namespace qd::util {

std::string WideToUtf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

uint64_t NowMs() { return GetTickCount64(); }

double NowSec() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

void MainImageRange(uintptr_t& lo, uintptr_t& hi) {
    static const auto range = [] {
        const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        return std::pair<uintptr_t, uintptr_t>(base, base + nt->OptionalHeader.SizeOfImage);
    }();
    lo = range.first;
    hi = range.second;
}

bool CommandLineHasFlag(std::wstring_view flag) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return false;
    bool found = false;
    for (int i = 1; i < argc && !found; ++i) {
        const std::wstring_view arg(argv[i]);
        found = arg.size() == flag.size() &&
                CompareStringOrdinal(arg.data(), static_cast<int>(arg.size()), flag.data(),
                                     static_cast<int>(flag.size()), TRUE) == CSTR_EQUAL;
    }
    LocalFree(argv);
    return found;
}

}  // namespace qd::util
