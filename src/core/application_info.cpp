#include "core/application_info.h"

#ifndef FPGA_ANALYZER_VERSION
#define FPGA_ANALYZER_VERSION "3.0.0"
#endif

namespace fpga {
ApplicationInfo application_info() noexcept {
    return {"FPGA HDL Static Analyzer", FPGA_ANALYZER_VERSION,
            "GJB10157 / GJB9765 HDL 静态分析与编码规则检查平台"};
}
} // namespace fpga
