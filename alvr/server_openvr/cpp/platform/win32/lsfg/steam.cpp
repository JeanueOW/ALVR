#include "steam.hpp"
#include <fstream>
#include <optional>
#include <string_view>
#include <system_error>
#include <windows.h>

namespace lsfg::steam {
namespace fs = std::filesystem;
namespace {
    fs::path registry_path(HKEY root, const wchar_t* key, const wchar_t* value, DWORD view = 0) {
        const DWORD flags = RRF_RT_REG_SZ | view;
        DWORD bytes = 0;
        if (RegGetValueW(root, key, value, flags, nullptr, nullptr, &bytes) != ERROR_SUCCESS
            || !bytes || bytes % sizeof(wchar_t) || bytes > 32768 * sizeof(wchar_t))
            return { };
        std::wstring data(bytes / sizeof(wchar_t) + 1, L'\0');
        bytes = static_cast<DWORD>(data.size() * sizeof(wchar_t));
        if (RegGetValueW(root, key, value, flags, nullptr, data.data(), &bytes) != ERROR_SUCCESS)
            return { };
        return data.c_str();
    }

    bool present(const fs::path& candidate) {
        std::error_code ec;
        return candidate.is_absolute() && fs::is_regular_file(candidate, ec);
    }

    // Steam writes one quoted key/value pair per line. Also accept inline objects and
    // trailing comments. A broken quote only discards the remainder of that line.
    std::optional<std::string> quoted_token(std::string_view& line) {
        const auto start = line.find_first_not_of(" \t\r");
        if (start == line.npos || line[start] != '"')
            return { };
        line.remove_prefix(start + 1);
        std::string result;
        while (!line.empty()) {
            char c = line.front();
            line.remove_prefix(1);
            if (c == '"')
                return result;
            if (c == '\\' && !line.empty() && (line.front() == '\\' || line.front() == '"')) {
                c = line.front();
                line.remove_prefix(1);
            }
            result += c;
        }
        return { };
    }
} // namespace

fs::path library_dll(const fs::path& steam_root) {
    if (!steam_root.is_absolute())
        return { };
    constexpr auto relative = L"steamapps/common/Lossless Scaling/Lossless.dll";
    if (auto file = steam_root / relative; present(file))
        return file;

    std::ifstream vdf(steam_root / L"steamapps/libraryfolders.vdf", std::ios::binary);
    std::string data;
    while (std::getline(vdf, data)) {
        std::string_view line(data);
        if (line.starts_with("\xef\xbb\xbf"))
            line.remove_prefix(3);
        while (!line.empty()) {
            auto start = line.find_first_not_of(" \t\r{}");
            if (start == line.npos || line.substr(start).starts_with("//"))
                break;
            line.remove_prefix(start);
            auto key = quoted_token(line);
            if (!key)
                break;
            auto value = quoted_token(line);
            if (*key != "path" || !value || value->empty() || value->find('\0') != value->npos)
                continue;
            try {
                fs::path library(std::u8string(value->begin(), value->end()));
                if (!library.is_absolute())
                    continue;
                if (auto file = library / relative; present(file))
                    return file;
            } catch (const std::system_error&) {
                // MSVC reports bad UTF-8 as system_error. Keep searching the other libraries.
            }
        }
    }
    return { };
}

fs::path installed_dll() {
    constexpr auto uninstall
        = LR"(SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Steam App 993090)";
    constexpr auto steam = LR"(Software\Valve\Steam)";
    for (DWORD view : { RRF_SUBKEY_WOW6432KEY, RRF_SUBKEY_WOW6464KEY }) {
        auto folder = registry_path(HKEY_LOCAL_MACHINE, uninstall, L"InstallLocation", view);
        if (folder.is_absolute() && present(folder / L"Lossless.dll"))
            return folder / L"Lossless.dll";
    }
    auto root = registry_path(HKEY_CURRENT_USER, steam, L"SteamPath");
    if (auto file = library_dll(root); !file.empty())
        return file;
    for (DWORD view : { RRF_SUBKEY_WOW6432KEY, RRF_SUBKEY_WOW6464KEY }) {
        auto fallback = registry_path(HKEY_LOCAL_MACHINE, steam, L"InstallPath", view);
        if (fallback == root)
            continue;
        if (auto file = library_dll(fallback); !file.empty())
            return file;
    }
    return { };
}
} // namespace lsfg::steam
