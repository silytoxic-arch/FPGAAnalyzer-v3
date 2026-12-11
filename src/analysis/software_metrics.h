#pragma once

#include "analysis/analyzer.h"

#include <cstddef>
#include <string>
#include <vector>

namespace fpga::analysis {

struct ModuleSizeEntry {
    std::string name;
    std::string file;
    std::size_t lineCount{0};
    bool isTopLevelFile{false};
};

struct IpCoreMetricInfo {
    std::string name;
    std::string type;    // "商用" or "自研"
    std::string version; // e.g. "v13.2" or "未标注"
    std::string source;  // e.g. "商用原语/IP 例化", "黑盒 IP 配置", "IP 封装源码"
    std::size_t instanceCount{0};
};

struct SoftwareMetricsSummary {
    // 1. 代码总行数 = 有效行数 + 单独注释行 + 空行
    std::size_t totalLines{0};
    // 2. 代码有效行数
    std::size_t effectiveLines{0};
    std::size_t commentLines{0};
    std::size_t blankLines{0};
    // 3. 注释率 (0.0 - 100.0, percentage)
    double commentRate{0.0};
    // 4. 总模块数
    std::size_t totalModules{0};
    // 5. 规模大于 1000 行的模块数
    std::size_t modulesOver1000Lines{0};
    std::vector<ModuleSizeEntry> largeModules;
    // 6. 最大模块的代码行数 (除顶层文件外)
    std::size_t maxNonTopModuleLines{0};
    std::string maxNonTopModuleName;
    std::string maxNonTopModuleFile;
    std::size_t maxOverallModuleLines{0};
    std::string maxOverallModuleName;
    // 7. 时钟域
    std::vector<std::string> clockDomains;
    // 8. IP 核 (名称、类型、版本)
    std::vector<IpCoreMetricInfo> ipCores;
};

[[nodiscard]] SoftwareMetricsSummary
computeSoftwareMetrics(const AnalysisResult& result);

} // namespace fpga::analysis
