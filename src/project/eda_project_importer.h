#pragma once

#include "analysis/power_on_policy.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fpga::project {

enum class EdaToolKind { Unknown, VivadoXpr, QuartusQsf, LiberoPrj };

struct EdaProjectImportResult {
    EdaToolKind tool{EdaToolKind::Unknown};
    std::filesystem::path projectFile;
    std::string projectName;
    std::optional<std::string> topModule;
    std::optional<std::string> devicePart;
    analysis::FpgaTechnology inferredTechnology{analysis::FpgaTechnology::Unspecified};
    std::vector<std::filesystem::path> hdlFiles;
    std::vector<std::filesystem::path> constraintFiles;
    std::vector<std::filesystem::path> includeDirectories;
    std::vector<std::string> defines;
    std::vector<std::string> errors;
};

[[nodiscard]] std::string_view edaToolKindName(EdaToolKind kind) noexcept;

[[nodiscard]] analysis::FpgaTechnology inferFpgaTechnologyFromPart(std::string_view part) noexcept;

[[nodiscard]] EdaProjectImportResult parseEdaProjectText(
    const std::filesystem::path& projectFile, std::string_view text);

[[nodiscard]] EdaProjectImportResult importEdaProject(const std::filesystem::path& projectFile);

} // namespace fpga::project
