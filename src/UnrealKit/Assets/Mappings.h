#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <vector>

#include "CppUE5Parse/IO/FileSource.h"
#include "UnrealKit/Core/Error.h"

namespace UnrealKit::Assets {

//! The Zstandard-compressed .usmap of the game executable.
std::expected<std::vector<std::byte>, Core::Error> generateMappings(const ue5parse::FileSource& executable, std::stop_token stop);
std::expected<std::vector<std::byte>, Core::Error> generateMappings(std::span<const char> executable, std::stop_token stop);

//! The file when it exists. Otherwise, it writes the result of generate to it and removes the other .usmap files of its folder.
//! The shipping executable of the game whose archives are in the folder: the largest *-Shipping file in Binaries of the project above its Content folder.
std::optional<std::filesystem::path> findGameExecutable(const std::filesystem::path& archiveDirectory);

//! The mappings that generate from the executable, cached in the cache folder under its name, size and write time, so they generate again once the game updates.
std::expected<std::filesystem::path, Core::Error> executableMappings(const std::filesystem::path& executable, std::stop_token stop);

std::expected<std::filesystem::path, Core::Error> cachedMappings(const std::filesystem::path& file, const std::function<std::expected<std::vector<std::byte>, Core::Error>()>& generate);

}
