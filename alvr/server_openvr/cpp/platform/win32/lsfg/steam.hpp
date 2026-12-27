#pragma once
#include <filesystem>

namespace lsfg::steam {
// Empty on a missing or unreadable installation. Never resolve relative Steam paths.
std::filesystem::path library_dll(const std::filesystem::path& steam_root);
std::filesystem::path installed_dll();
} // namespace lsfg::steam
