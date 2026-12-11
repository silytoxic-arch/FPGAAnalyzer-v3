#include "project/eda_project_importer.h"
#include "core/platform_path.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <set>
#include <sstream>

namespace fpga::project {
namespace {

std::string lowerAscii(std::string_view s) {
    std::string out;
    out.resize(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        out[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
    }
    return out;
}

std::string trim(std::string_view s) {
    std::size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    std::size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return std::string(s.substr(a, b - a));
}

std::string unquote(std::string_view s) {
    std::string out = trim(s);
    if (out.size() >= 2 &&
        ((out.front() == '"' && out.back() == '"') ||
         (out.front() == '\'' && out.back() == '\'') ||
         (out.front() == '{' && out.back() == '}'))) {
        return out.substr(1, out.size() - 2);
    }
    return out;
}

bool isHdlExtension(const std::filesystem::path& p) {
    const auto ext = lowerAscii(core::pathToUtf8(p.extension()));
    return ext == ".v" || ext == ".vh" || ext == ".sv" || ext == ".svh" ||
           ext == ".vhd" || ext == ".vhdl";
}

bool isConstraintExtension(const std::filesystem::path& p) {
    const auto ext = lowerAscii(core::pathToUtf8(p.extension()));
    return ext == ".xdc" || ext == ".sdc" || ext == ".ucf";
}

std::filesystem::path resolveProjectPath(
    const std::filesystem::path& baseDir, std::string rawPath) {
    // Expand Vivado $PPRDIR / $PSRCDIR tokens
    for (const std::string_view token : {"$PPRDIR/", "$PPRDIR\\", "$PPRDIR"}) {
        if (rawPath.starts_with(token)) {
            rawPath.erase(0, token.size());
            break;
        }
    }
    std::replace(rawPath.begin(), rawPath.end(), '\\', '/');
    std::filesystem::path p = core::pathFromUtf8(rawPath);
    if (p.is_relative()) return (baseDir / p).lexically_normal();
    return p.lexically_normal();
}

std::optional<std::string> xmlAttribute(std::string_view tag, std::string_view attrName) {
    const std::string needle = std::string(attrName) + "=";
    std::size_t pos = tag.find(needle);
    while (pos != std::string_view::npos) {
        if (pos == 0 || std::isspace(static_cast<unsigned char>(tag[pos - 1]))) {
            const std::size_t valStart = pos + needle.size();
            if (valStart < tag.size() && (tag[valStart] == '"' || tag[valStart] == '\'')) {
                const char q = tag[valStart];
                const std::size_t valEnd = tag.find(q, valStart + 1);
                if (valEnd != std::string_view::npos) {
                    return std::string(tag.substr(valStart + 1, valEnd - valStart - 1));
                }
            }
        }
        pos = tag.find(needle, pos + 1);
    }
    return std::nullopt;
}

std::vector<std::string> splitWhitespaceQuoted(std::string_view line) {
    std::vector<std::string> parts;
    std::string cur;
    bool inQuotes = false;
    int braceDepth = 0;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '#' && !inQuotes && braceDepth == 0 && cur.empty()) break;
        if (c == '"' && braceDepth == 0) { inQuotes = !inQuotes; continue; }
        if (!inQuotes) {
            if (c == '{') { ++braceDepth; if (braceDepth == 1) continue; }
            else if (c == '}' && braceDepth > 0) { --braceDepth; if (braceDepth == 0) continue; }
        }
        if (!inQuotes && braceDepth == 0 && std::isspace(static_cast<unsigned char>(c))) {
            if (!cur.empty()) { parts.push_back(std::move(cur)); cur.clear(); }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) parts.push_back(std::move(cur));
    return parts;
}

void addUniquePath(std::vector<std::filesystem::path>& vec,
                   std::set<std::filesystem::path>& seen,
                   const std::filesystem::path& path) {
    if (seen.insert(path).second) vec.push_back(path);
}

void parseVivadoXpr(const std::filesystem::path& baseDir, std::string_view text,
                    EdaProjectImportResult& out) {
    std::set<std::filesystem::path> seenHdl, seenConstraints, seenInc;
    bool inSimFileset = false;
    bool currentFileDisabled = false;
    std::optional<std::filesystem::path> pendingFile;

    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t lt = text.find('<', pos);
        if (lt == std::string_view::npos) break;
        const std::size_t gt = text.find('>', lt + 1);
        if (gt == std::string_view::npos) break;
        const std::string_view tag = text.substr(lt + 1, gt - lt - 1);
        pos = gt + 1;

        if (tag.starts_with("FileSet ") || tag.starts_with("FileSet\t")) {
            const auto type = xmlAttribute(tag, "Type");
            const auto name = xmlAttribute(tag, "Name");
            inSimFileset = (type && lowerAscii(*type) == "simulationsrcs") ||
                           (name && lowerAscii(*name).starts_with("sim"));
            continue;
        }
        if (tag.starts_with("/FileSet")) {
            inSimFileset = false;
            continue;
        }
        if (tag.starts_with("File ") || tag.starts_with("File\t")) {
            pendingFile.reset();
            currentFileDisabled = false;
            if (!inSimFileset) {
                if (const auto raw = xmlAttribute(tag, "Path")) {
                    pendingFile = resolveProjectPath(baseDir, *raw);
                    if (tag.ends_with("/")) {
                        if (isHdlExtension(*pendingFile)) addUniquePath(out.hdlFiles, seenHdl, *pendingFile);
                        else if (isConstraintExtension(*pendingFile)) addUniquePath(out.constraintFiles, seenConstraints, *pendingFile);
                        pendingFile.reset();
                    }
                }
            }
            continue;
        }
        if (tag.starts_with("/File") && !tag.starts_with("/FileSet")) {
            if (pendingFile && !currentFileDisabled) {
                if (isHdlExtension(*pendingFile)) addUniquePath(out.hdlFiles, seenHdl, *pendingFile);
                else if (isConstraintExtension(*pendingFile)) addUniquePath(out.constraintFiles, seenConstraints, *pendingFile);
            }
            pendingFile.reset();
            currentFileDisabled = false;
            continue;
        }
        if (tag.starts_with("Attr ")) {
            const auto name = xmlAttribute(tag, "Name");
            const auto val = xmlAttribute(tag, "Val");
            if (name && val && *name == "UsedIn" && lowerAscii(*val) == "simulation") {
                // Only disable if exclusively simulation (handled conservatively if UsedInSynthesis is false)
            }
            if (name && val && *name == "UsedInSynthesis" && lowerAscii(*val) == "false") {
                currentFileDisabled = true;
            }
            continue;
        }
        if (tag.starts_with("Option ")) {
            const auto name = xmlAttribute(tag, "Name");
            const auto val = xmlAttribute(tag, "Val");
            if (!name || !val || val->empty()) continue;
            if (*name == "TopModule" && !inSimFileset) {
                out.topModule = *val;
            } else if (*name == "Part" && !out.devicePart) {
                out.devicePart = *val;
            } else if (*name == "IncludePath" && !inSimFileset) {
                std::istringstream ss(*val);
                std::string dir;
                while (ss >> dir) addUniquePath(out.includeDirectories, seenInc, resolveProjectPath(baseDir, dir));
            } else if (*name == "VerilogDefine" && !inSimFileset) {
                std::istringstream ss(*val);
                std::string def;
                while (ss >> def) out.defines.push_back(def);
            }
        }
    }
}

void parseQuartusQsf(const std::filesystem::path& baseDir, std::string_view text,
                     EdaProjectImportResult& out) {
    std::set<std::filesystem::path> seenHdl, seenConstraints, seenInc;
    std::istringstream stream{std::string(text)};
    std::string line;
    while (std::getline(stream, line)) {
        const auto args = splitWhitespaceQuoted(line);
        if (args.size() < 4 || lowerAscii(args[0]) != "set_global_assignment") continue;
        std::string name;
        std::string value;
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (lowerAscii(args[i]) == "-name" && i + 2 < args.size()) {
                name = lowerAscii(args[i + 1]);
                value = unquote(args[i + 2]);
                break;
            }
        }
        if (name.empty() || value.empty()) continue;
        if (name == "verilog_file" || name == "systemverilog_file" || name == "vhdl_file") {
            addUniquePath(out.hdlFiles, seenHdl, resolveProjectPath(baseDir, value));
        } else if (name == "sdc_file") {
            addUniquePath(out.constraintFiles, seenConstraints, resolveProjectPath(baseDir, value));
        } else if (name == "top_level_entity") {
            out.topModule = value;
        } else if (name == "device" || name == "family") {
            if (name == "device" || !out.devicePart) out.devicePart = value;
        } else if (name == "search_path") {
            addUniquePath(out.includeDirectories, seenInc, resolveProjectPath(baseDir, value));
        } else if (name == "verilog_macro") {
            out.defines.push_back(value);
        }
    }
}

void parseLiberoPrj(const std::filesystem::path& baseDir, std::string_view text,
                    EdaProjectImportResult& out) {
    std::set<std::filesystem::path> seenHdl, seenConstraints, seenInc;
    std::istringstream stream{std::string(text)};
    std::string line;
    while (std::getline(stream, line)) {
        const auto args = splitWhitespaceQuoted(line);
        if (args.size() < 2) continue;
        const auto cmd = lowerAscii(args[0]);
        if (cmd == "add_file") {
            std::string filePath;
            bool isConstraint = false;
            for (std::size_t i = 1; i < args.size(); ++i) {
                const auto low = lowerAscii(args[i]);
                if (low == "-constraint" || low == "-fpga_constraint") isConstraint = true;
                else if (low == "-verilog" || low == "-vhdl" || low == "-lib") {
                    if (low == "-lib" && i + 1 < args.size()) ++i;
                } else if (!args[i].starts_with("-")) {
                    filePath = unquote(args[i]);
                }
            }
            if (!filePath.empty()) {
                const auto resolved = resolveProjectPath(baseDir, filePath);
                if (isConstraint || isConstraintExtension(resolved))
                    addUniquePath(out.constraintFiles, seenConstraints, resolved);
                else if (isHdlExtension(resolved))
                    addUniquePath(out.hdlFiles, seenHdl, resolved);
            }
        } else if (cmd == "set_option" && args.size() >= 3) {
            const auto opt = lowerAscii(args[1]);
            const auto val = unquote(args[2]);
            if (opt == "-top_module") out.topModule = val;
            else if (opt == "-part" || opt == "-technology") {
                if (opt == "-part" || !out.devicePart) out.devicePart = val;
            } else if (opt == "-include_path") {
                addUniquePath(out.includeDirectories, seenInc, resolveProjectPath(baseDir, val));
            }
        }
    }
}

} // namespace

std::string_view edaToolKindName(EdaToolKind kind) noexcept {
    switch (kind) {
    case EdaToolKind::VivadoXpr: return "Vivado (.xpr)";
    case EdaToolKind::QuartusQsf: return "Quartus (.qsf)";
    case EdaToolKind::LiberoPrj: return "Libero/Synplify (.prj)";
    case EdaToolKind::Unknown: return "Unknown";
    }
    return "Unknown";
}

analysis::FpgaTechnology inferFpgaTechnologyFromPart(std::string_view part) noexcept {
    if (part.empty()) return analysis::FpgaTechnology::Unspecified;
    const auto low = lowerAscii(part);
    // Non-SRAM (Flash / Antifuse) FPGA families: Microchip/Microsemi/Actel & radiation-hardened parts
    if (low.starts_with("a3p") || low.starts_with("agl") || low.starts_with("m2s") ||
        low.starts_with("m2gl") || low.starts_with("mpf") || low.starts_with("rt4g") ||
        low.starts_with("rtg4") || low.starts_with("rtax") || low.starts_with("ax") ||
        low.find("proasic") != std::string::npos || low.find("igloo") != std::string::npos ||
        low.find("smartfusion") != std::string::npos || low.find("polarfire") != std::string::npos ||
        low.find("antifuse") != std::string::npos || low.find("flash") != std::string::npos) {
        return analysis::FpgaTechnology::NonSram;
    }
    // SRAM-based FPGA families: Xilinx/AMD (xc7, xcku, xcvu, xczu, xcvp, xq7), Intel/Altera (ep, 5c, 10m, 10a, ag, cyclone, stratix, arria), Lattice (lfe, ice40)
    if (low.starts_with("xc") || low.starts_with("xq") || low.starts_with("ep") ||
        low.starts_with("5c") || low.starts_with("5s") || low.starts_with("5a") ||
        low.starts_with("10a") || low.starts_with("10c") || low.starts_with("10g") ||
        low.starts_with("lfe") || low.find("cyclone") != std::string::npos ||
        low.find("stratix") != std::string::npos || low.find("arria") != std::string::npos ||
        low.find("kintex") != std::string::npos || low.find("virtex") != std::string::npos ||
        low.find("artix") != std::string::npos || low.find("zynq") != std::string::npos ||
        low.find("versal") != std::string::npos) {
        return analysis::FpgaTechnology::Sram;
    }
    return analysis::FpgaTechnology::Unspecified;
}

EdaProjectImportResult parseEdaProjectText(
    const std::filesystem::path& projectFile, std::string_view text) {
    EdaProjectImportResult out;
    out.projectFile = projectFile;
    out.projectName = core::pathToUtf8(projectFile.stem());
    const auto ext = lowerAscii(core::pathToUtf8(projectFile.extension()));
    const auto baseDir = projectFile.has_parent_path() ? projectFile.parent_path() : std::filesystem::path(".");

    if (ext == ".xpr") {
        out.tool = EdaToolKind::VivadoXpr;
        parseVivadoXpr(baseDir, text, out);
    } else if (ext == ".qsf") {
        out.tool = EdaToolKind::QuartusQsf;
        parseQuartusQsf(baseDir, text, out);
    } else if (ext == ".prj") {
        out.tool = EdaToolKind::LiberoPrj;
        parseLiberoPrj(baseDir, text, out);
    } else {
        out.errors.push_back("不支持的 EDA 工程文件格式（仅支持 .xpr / .qsf / .prj）：" + core::pathToUtf8(projectFile));
        return out;
    }

    if (out.devicePart) {
        out.inferredTechnology = inferFpgaTechnologyFromPart(*out.devicePart);
    }
    return out;
}

EdaProjectImportResult importEdaProject(const std::filesystem::path& projectFile) {
    std::ifstream in(projectFile, std::ios::binary);
    if (!in) {
        EdaProjectImportResult out;
        out.projectFile = projectFile;
        out.errors.push_back("无法打开 EDA 工程文件：" + core::pathToUtf8(projectFile));
        return out;
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    return parseEdaProjectText(projectFile, buf.str());
}

} // namespace fpga::project
