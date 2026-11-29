#include <cstddef>
#include <expected>
#include <filesystem>
#include <format>
#include <print>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "CppUE5Parse/Core/Versions.h"
#include "Engine/Source/Runtime/CoreUObject/UObject/LinkerLoad.h"
#include "RefGenNatives.h"
#include "UnrealKit/Assets/Provider.h"
#include "UnrealKit/Export/MapExport.h"
#include "UnrealKit/Export/MapReader.h"
#include "UnrealKit/Platform/FileSource.h"
#include "UnrealKit/Transport/Importer.h"
#include "UnrealKit/Transport/SceneSession.h"

namespace {

constexpr int success = 0;
constexpr int failure = 1;
constexpr int usageError = 2;
//! blender_test.py reads exit code 77 as a skipped test.
constexpr int skipped = 77;
constexpr std::string_view aesKey = "52656647656e546573744b657930313233343536373839616263646566676869";

std::string titleOf(const std::string_view path) {
    const std::string_view name = path.substr(path.rfind('/') + 1);
    return std::string(name.substr(0, name.find('.')));
}

//! A cook is <version>.pak, or <version>.utoc and .ucas beside <version>-global.utoc and .ucas.
std::expected<std::vector<std::unique_ptr<ue5parse::FileSource>>, UnrealKit::Core::Error> openCook(const std::filesystem::path& directory,
                                                                                                   const std::string_view version) {
    std::vector<std::unique_ptr<ue5parse::FileSource>> archives;
    for (const std::string_view name : {".pak", ".utoc", ".ucas", "-global.utoc", "-global.ucas"}) {
        const std::filesystem::path path = directory / (std::string(version) + std::string(name));
        if (!std::filesystem::exists(path))
            continue;
        auto source = UnrealKit::Platform::openFileSource(path);
        if (!source)
            return UnrealKit::Core::fail("cook", std::format("'{}' cannot be opened.", path.string()));
        archives.push_back(std::move(*source));
    }
    if (archives.empty())
        return UnrealKit::Core::fail("cook", std::format("'{}' has no cook of {}.", directory.string(), version));
    return archives;
}

std::expected<void, UnrealKit::Core::Error> mount(UnrealKit::Assets::Provider& provider, const std::filesystem::path& directory,
                                                  const std::string_view version) {
    ue5parse::runtime::SetLoadProblemHandler(
        [](const char* code, const ue5parse::runtime::FString& message) { std::println(stderr, "PROBLEM {} {}", code, message.ToUtf8()); });
    const std::optional<ue5parse::EGame> game = ue5parse::parseGame(version);
    if (!game)
        return UnrealKit::Core::fail("usage", std::format("{} has no game preset.", version));
    test::refgen::registerNatives(*game);
    auto archives = openCook(directory, version);
    if (!archives)
        return std::unexpected(archives.error());
    UnrealKit::Assets::MountOptions options{
        .game = *game, .archives = std::move(*archives), .aesKey = std::string(aesKey), .debugViewShader = "FDebugViewModePS"};
    return provider.mount(std::move(options), std::stop_token());
}

std::expected<int, UnrealKit::Core::Error> sendMap(const std::filesystem::path& directory, const std::string_view version, const std::string_view path) {
    UnrealKit::Assets::Provider provider;
    if (auto mounted = mount(provider, directory, version); !mounted)
        return std::unexpected(mounted.error());
    if (const auto package = provider.getFiles().loadPackage(path.substr(0, path.find('.')));
        !package && package.error().code == ue5parse::ErrorCode::MissingPackage) {
        std::println("The cook of {} has no {}.", version, path);
        return skipped;
    }
    UnrealKit::Transport::SceneSession session(UnrealKit::Transport::Importer::Blender, {}, [](const std::string_view importerVersion) {
        std::println(stderr, "WARN The importer is version '{}'.", importerVersion);
    });
    UnrealKit::Export::MapReader source({});
    source.open(path);
    const auto result = UnrealKit::Export::sendMap(provider, session, source, path, titleOf(path), std::stop_token(), {});
    if (!result)
        return std::unexpected(result.error());
    bool failed = false;
    for (const UnrealKit::Core::Diagnostic& diagnostic : result->diagnostics) {
        const bool error = diagnostic.severity == UnrealKit::Core::Severity::Error;
        std::println(stderr, "{} {}: {} ({})", error ? "ERR" : "WARN", diagnostic.code, diagnostic.message, diagnostic.subject);
        failed |= error;
    }
    std::println("Sent {} with {} places.", result->title, result->places);
    return failed ? failure : success;
}

}

int main(const int argc, char** argv) {
    const std::span<char* const> arguments(argv + 1, static_cast<std::size_t>(argc - 1));
    if (arguments.size() != 3) {
        std::println(stderr, "Use: <cook directory> <engine version> <map object path>.");
        return usageError;
    }
    const auto result = sendMap(arguments[0], arguments[1], arguments[2]);
    if (result)
        return *result;
    std::println(stderr, "{} ({})", result.error().message, result.error().code);
    return failure;
}
