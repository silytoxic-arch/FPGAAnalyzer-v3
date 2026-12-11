#include "analysis/software_metrics.h"
#include "core/platform_path.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <set>
#include <string_view>
#include <unordered_map>

namespace fpga::analysis {
namespace {

std::string toLowerAscii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char ch : text) {
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
}

bool startsWithAny(std::string_view lowerName,
                   const std::initializer_list<std::string_view>& prefixes) {
    for (const auto prefix : prefixes) {
        if (lowerName.starts_with(prefix)) return true;
    }
    return false;
}

bool equalsAny(std::string_view lowerName,
               const std::initializer_list<std::string_view>& names) {
    for (const auto name : names) {
        if (lowerName == name) return true;
    }
    return false;
}

bool isCommercialVendorIpName(std::string_view rawName) {
    const std::string name = toLowerAscii(rawName);
    if (name.empty()) return false;

    // Exact Xilinx / AMD / Intel / Lattice / Gowin / Microchip primitives
    if (equalsAny(name, {
            "bufg", "bufgce", "bufgmux", "bufgmux_ctrl", "bufr", "bufio",
            "bufh", "bufhce", "bufmr", "bufmrce", "bufg_gt", "bufg_ps",
            "ibuf", "ibufds", "ibufg", "ibufgds", "obuf", "obufds", "obuft",
            "obuftds", "iobuf", "iobufds", "iddr", "iddr2", "oddr", "oddr2",
            "iddre1", "oddre1", "idelayctrl", "icape2", "icape3", "startupe2",
            "startupe3", "xadc", "sysmon", "dna_port", "efuse_usr", "bscane2",
            "pll_base", "pll_adv", "dcm", "dcm_sp", "dcm_adv", "dcm_base",
            "altpll", "altclkctrl", "altsyncram", "scfifo", "dcfifo", "iopll",
            "osch", "rpll", "gnd", "vcc"})) {
        return true;
    }

    // Well-known commercial FPGA IP & primitive prefixes
    if (startsWithAny(name, {
            // Xilinx / AMD primitives & Vivado/ISE IP
            "bufg_", "ibuf", "obuf", "iobuf", "iserdes", "oserdes",
            "idelay", "odelay", "mmcme", "mmcm_", "plle", "pll_base",
            "dcm_", "dsp48", "ramb18", "ramb36", "ramb16", "fifo18", "fifo36",
            "bram_", "srl16", "srlc32", "gtxe", "gthe", "gtye", "gtpe", "gtze",
            "clk_wiz", "fifo_generator", "blk_mem_gen", "dist_mem_gen",
            "xfft", "fir_compiler", "dds_compiler", "cordic", "mult_gen",
            "div_gen", "floating_point", "c_addsub", "c_counter_binary",
            "c_shift_ram", "c_accum", "ila_", "vio_", "jtag_axi",
            "proc_sys_reset", "mig_7series", "ddr3_", "ddr4_", "axi_",
            "tri_mode_ethernet_mac", "aurora_", "pcie_", "jesd204", "xdma",
            "v_tc", "v_axi4s", "axis_", "smartconnect", "microblaze",
            "processing_system7", "zynq_ultra_ps", "selectio_wiz",
            "gtwizard", "jesd204", "ten_gig_eth", "gig_ethernet_pcs_pma",
            // Intel / Altera primitives & Quartus IP
            "altpll", "altclkctrl", "altsyncram", "altddio", "altfp_",
            "altmult_", "altshift_", "altlvds", "altgx", "altera_", "lpm_",
            "ram_1port", "ram_2port", "rom_1port", "rom_2port",
            // Lattice / Gowin / Pango / Microchip / Fudan Micro
            "ehxpll", "ebr_", "gowin_", "drm_", "gtp_", "ipm_", "fmsh_",
            "actel_", "microsemi_", "coreaxi", "corefifo", "coreram"})) {
        return true;
    }
    return false;
}

std::string extractVersionFromName(std::string_view name) {
    // Match patterns like _v13_2, _v6_0_1, _v2_1, _rev1_0
    const std::string lower = toLowerAscii(name);
    for (std::size_t i = 0; i + 2 < lower.size(); ++i) {
        if ((lower[i] == '_' || lower[i] == '-') &&
            lower[i + 1] == 'v' &&
            std::isdigit(static_cast<unsigned char>(lower[i + 2]))) {
            std::string ver = "v";
            std::size_t j = i + 2;
            while (j < lower.size() &&
                   (std::isdigit(static_cast<unsigned char>(lower[j])) ||
                    lower[j] == '_' || lower[j] == '.')) {
                if (lower[j] == '_') {
                    if (j + 1 < lower.size() &&
                        std::isdigit(static_cast<unsigned char>(lower[j + 1]))) {
                        ver.push_back('.');
                    } else {
                        break;
                    }
                } else {
                    ver.push_back(lower[j]);
                }
                ++j;
            }
            if (ver.size() >= 2) return ver;
        }
    }
    return {};
}

std::string extractVersionFromHeader(std::string_view header) {
    const std::string lower = toLowerAscii(header);
    // Look for "version", "ip_version", "rev" followed by digits like 13.2 or v1.0
    const std::array<std::string_view, 5> keys{
        "ip_version", "version", "版本", "rev.", "revision"};
    for (const auto key : keys) {
        std::size_t pos = 0;
        while ((pos = lower.find(key, pos)) != std::string::npos) {
            std::size_t cur = pos + key.size();
            while (cur < lower.size() &&
                   (lower[cur] == ' ' || lower[cur] == '\t' || lower[cur] == ':' ||
                    lower[cur] == '=' || lower[cur] == '-' ||
                    static_cast<unsigned char>(lower[cur]) == 0xEF ||
                    static_cast<unsigned char>(lower[cur]) == 0xBC ||
                    static_cast<unsigned char>(lower[cur]) == 0x9A)) {
                ++cur;
            }
            if (cur < lower.size() && (lower[cur] == 'v' || lower[cur] == 'r') &&
                cur + 1 < lower.size() &&
                std::isdigit(static_cast<unsigned char>(lower[cur + 1]))) {
                ++cur;
            }
            if (cur < lower.size() && std::isdigit(static_cast<unsigned char>(lower[cur]))) {
                std::string ver = "v";
                while (cur < lower.size() &&
                       (std::isdigit(static_cast<unsigned char>(lower[cur])) ||
                        lower[cur] == '.')) {
                    ver.push_back(lower[cur]);
                    ++cur;
                }
                while (!ver.empty() && ver.back() == '.') ver.pop_back();
                if (ver.size() >= 2) return ver;
            }
            pos += key.size();
        }
    }
    // Also check standalone " v13.2 " or " v6.0 " inside IP generator comments
    for (std::size_t i = 0; i + 4 < lower.size(); ++i) {
        if ((i == 0 || !std::isalnum(static_cast<unsigned char>(lower[i - 1]))) &&
            lower[i] == 'v' &&
            std::isdigit(static_cast<unsigned char>(lower[i + 1]))) {
            std::size_t cur = i + 1;
            bool hasDot = false;
            std::string ver = "v";
            while (cur < lower.size() &&
                   (std::isdigit(static_cast<unsigned char>(lower[cur])) ||
                    lower[cur] == '.')) {
                if (lower[cur] == '.') hasDot = true;
                ver.push_back(lower[cur]);
                ++cur;
            }
            while (!ver.empty() && ver.back() == '.') ver.pop_back();
            if (hasDot && ver.size() >= 4) return ver;
        }
    }
    return {};
}

std::string readHeaderSnippet(const std::string& content, std::size_t maxLines = 60) {
    std::string out;
    std::size_t lines = 0;
    std::size_t pos = 0;
    while (pos < content.size() && lines < maxLines) {
        const auto nl = content.find('\n', pos);
        const auto end = (nl == std::string::npos) ? content.size() : nl;
        out.append(content, pos, end - pos);
        out.push_back('\n');
        ++lines;
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return out;
}

bool containsAny(std::string_view haystack,
                 const std::initializer_list<std::string_view>& needles) {
    for (const auto needle : needles) {
        if (haystack.find(needle) != std::string_view::npos) return true;
    }
    return false;
}

} // namespace

SoftwareMetricsSummary computeSoftwareMetrics(const AnalysisResult& result) {
    SoftwareMetricsSummary summary;

    // 1–3. Line counts & comment rate
    summary.totalLines = result.lineStatistics.total.total;
    summary.effectiveLines = result.lineStatistics.total.code;
    summary.commentLines = result.lineStatistics.total.comment;
    summary.blankLines = result.lineStatistics.total.blank;
    summary.commentRate = summary.totalLines > 0
        ? (100.0 * static_cast<double>(summary.commentLines) /
           static_cast<double>(summary.totalLines))
        : 0.0;

    // 4. Total modules
    summary.totalModules = result.structure.size();

    // Map normalized file path -> file total lines (fallback if unit.lineCount == 0)
    std::unordered_map<std::string, std::size_t> fileLineCounts;
    for (const auto& f : result.lineStatistics.files) {
        fileLineCounts[core::pathToGenericUtf8(f.file)] = f.lines.total;
    }

    // Identify top-level file(s) for metric #6 ("除顶层文件外")
    // Prefer true hierarchy roots (topLevel && !instances.empty());
    // if none instantiate submodules, fall back to all topLevel files.
    std::set<std::string> topLevelFiles;
    for (const auto& unit : result.structure) {
        if (unit.topLevel && !unit.instances.empty()) {
            topLevelFiles.insert(core::pathToGenericUtf8(unit.location.file));
        }
    }
    if (topLevelFiles.empty()) {
        for (const auto& unit : result.structure) {
            if (unit.topLevel) {
                topLevelFiles.insert(core::pathToGenericUtf8(unit.location.file));
            }
        }
    }

    // 5–6. Modules > 1000 lines & max non-top module lines
    for (const auto& unit : result.structure) {
        const std::string fileKey = core::pathToGenericUtf8(unit.location.file);
        std::size_t lines = unit.lineCount;
        if (lines == 0) {
            if (const auto it = fileLineCounts.find(fileKey); it != fileLineCounts.end()) {
                lines = it->second;
            }
        }
        const bool isTopFile = topLevelFiles.contains(fileKey);

        if (lines > 1000) {
            ++summary.modulesOver1000Lines;
            summary.largeModules.push_back({unit.name, fileKey, lines, isTopFile});
        }
        if (lines > summary.maxOverallModuleLines) {
            summary.maxOverallModuleLines = lines;
            summary.maxOverallModuleName = unit.name;
        }
        if (!isTopFile && lines > summary.maxNonTopModuleLines) {
            summary.maxNonTopModuleLines = lines;
            summary.maxNonTopModuleName = unit.name;
            summary.maxNonTopModuleFile = fileKey;
        }
    }
    std::sort(summary.largeModules.begin(), summary.largeModules.end(),
              [](const ModuleSizeEntry& a, const ModuleSizeEntry& b) {
                  return a.lineCount != b.lineCount ? a.lineCount > b.lineCount
                                                    : a.name < b.name;
              });

    // 7. Clock domains (deduplicated case-insensitively, preserving first-seen casing)
    std::map<std::string, std::string> clockMap;
    for (const auto& unit : result.structure) {
        for (const auto& clk : unit.clocks) {
            if (clk.signal.empty()) continue;
            clockMap.try_emplace(toLowerAscii(clk.signal), clk.signal);
        }
        for (const auto& seq : unit.sequentialProcesses) {
            if (!seq.clock.empty()) {
                clockMap.try_emplace(toLowerAscii(seq.clock), seq.clock);
            }
            for (const auto& ce : seq.clockEvents) {
                if (!ce.signal.empty()) {
                    clockMap.try_emplace(toLowerAscii(ce.signal), ce.signal);
                }
            }
        }
    }
    summary.clockDomains.reserve(clockMap.size());
    for (const auto& [_, signal] : clockMap) {
        summary.clockDomains.push_back(signal);
    }

    // 8. IP cores (名称、类型：商用/自研、版本)
    std::map<std::string, IpCoreMetricInfo> ipMap;
    const auto upsertIp = [&](const std::string& name, const std::string& type,
                              const std::string& version, const std::string& source,
                              std::size_t incCount) {
        const std::string key = toLowerAscii(name);
        if (key.empty()) return;
        auto it = ipMap.find(key);
        if (it == ipMap.end()) {
            ipMap.emplace(key, IpCoreMetricInfo{
                name,
                type.empty() ? "自研" : type,
                version.empty() ? "未标注" : version,
                source,
                incCount});
        } else {
            it->second.instanceCount += incCount;
            if (it->second.type != "商用" && type == "商用") {
                it->second.type = "商用";
            }
            if ((it->second.version.empty() || it->second.version == "未标注") &&
                !version.empty() && version != "未标注") {
                it->second.version = version;
            }
        }
    };

    // 8a. Detect IP wrapper files from source header comments (Vivado/ISE/Quartus/Gowin/etc.)
    std::unordered_map<std::string, std::string> fileFirstUnit;
    for (const auto& unit : result.structure) {
        const std::string fileKey = core::pathToGenericUtf8(unit.location.file);
        fileFirstUnit.try_emplace(fileKey, unit.name);
    }
    for (const auto& snap : result.sourceSnapshots) {
        const std::string header = readHeaderSnippet(snap.content(), 60);
        const std::string lowerHeader = toLowerAscii(header);
        const bool hasCommercialBanner = containsAny(lowerHeader, {
            "xilinx", "vivado", "core generator", "amd, inc",
            "altera", "intel corporation", "quartus", "megawizard", "megafunction",
            "lattice semiconductor", "gowin semiconductor", "pango microsystems",
            "microsemi", "actel", "synopsys designware"});
        const bool hasIpMarker = containsAny(lowerHeader, {
            "ip core", "ip_version", "core name", "megafunction", "megawizard",
            "core generator", "generated by vivado", "generated by quartus",
            "ip核", "ip 核", "商用ip", "自研ip"});
        if (!hasCommercialBanner && !hasIpMarker) continue;

        const std::string fileKey = core::pathToGenericUtf8(snap.path());
        std::string ipName;
        if (const auto it = fileFirstUnit.find(fileKey); it != fileFirstUnit.end()) {
            ipName = it->second;
        } else {
            ipName = core::pathToGenericUtf8(snap.path().stem());
        }
        const bool explicitCustom = containsAny(lowerHeader, {
            "自研ip", "自研 ip", "custom ip", "internal ip", "in-house ip"});
        const std::string type = (hasCommercialBanner && !explicitCustom) ? "商用" : "自研";
        std::string version = extractVersionFromHeader(header);
        if (version.empty()) version = extractVersionFromName(ipName);
        upsertIp(ipName, type, version, "IP 封装源码", 0);
    }

    // 8b. Detect instantiated blackbox / commercial IP cores across hierarchy
    for (const auto& unit : result.structure) {
        for (const auto& inst : unit.instances) {
            const bool commercialName = isCommercialVendorIpName(inst.target);
            const bool alreadyDetected = ipMap.contains(toLowerAscii(inst.target));
            if (inst.external || (!inst.resolved && commercialName) || alreadyDetected) {
                const std::string type = commercialName ? "商用" : "自研";
                const std::string ver = extractVersionFromName(inst.target);
                const std::string src = inst.external
                    ? "黑盒 IP 配置"
                    : (commercialName ? "商用原语/IP 例化" : "IP 封装源码");
                upsertIp(inst.target, type, ver, src, 1);
            }
        }
    }

    summary.ipCores.reserve(ipMap.size());
    for (auto& [_, info] : ipMap) {
        summary.ipCores.push_back(std::move(info));
    }

    return summary;
}

} // namespace fpga::analysis
