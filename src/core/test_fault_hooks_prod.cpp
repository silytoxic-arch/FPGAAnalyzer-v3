#include "core/safe_file_io.h"

// Production link unit (`fpga_test_hooks_prod`): zero fault-injection state or capability.
// Linked exclusively by production binaries (`fpga_analyzer_cli`, `fpga_analyzer`).

namespace fpga::core::detail {

AtomicWriteFault queryInjectedAtomicWriteFault(const std::filesystem::path&) {
    return AtomicWriteFault::None;
}

bool queryInjectedRollbackFailure(const std::filesystem::path&) {
    return false;
}

void notifyTransactionSyncPoint(TransactionSyncPoint, const std::filesystem::path&) {}

bool queryInjectedDirEnumStartFault(const std::filesystem::path&, std::error_code&) {
    return false;
}

bool queryInjectedDirEnumIncrementFault(const std::filesystem::path&,
                                        std::size_t,
                                        bool,
                                        std::error_code&) {
    return false;
}

} // namespace fpga::core::detail
