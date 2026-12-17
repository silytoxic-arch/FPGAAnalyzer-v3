#include "core/safe_file_io.h"

// Test-only link unit (`fpga_test_hooks_test`): provides scoped fault-injection guards
// for unit/hardening tests ONLY. NEVER linked into production CLI or GUI executables.

namespace fpga::core {
namespace {

thread_local AtomicWriteFault g_injectedWriteFault = AtomicWriteFault::None;
thread_local std::optional<std::filesystem::path> g_injectedWriteTarget;
thread_local bool g_injectedRollbackFail = false;
thread_local std::optional<std::filesystem::path> g_injectedRollbackTarget;

thread_local DirEnumFaultMode g_injectedDirFault = DirEnumFaultMode::None;
thread_local std::optional<std::filesystem::path> g_injectedDirTarget;
thread_local std::size_t g_injectedDirStep = 1;
thread_local ScopedTransactionSyncHook::Callback g_txSyncCallback;

bool matchesTargetPath(const std::filesystem::path& target,
                       const std::optional<std::filesystem::path>& filter) {
    if (!filter.has_value()) return true;
    return pathsResolveToSameTarget(target, *filter);
}

} // namespace

ScopedAtomicWriteFault::ScopedAtomicWriteFault(AtomicWriteFault fault,
                                               std::optional<std::filesystem::path> targetMatch)
    : prevFault_(g_injectedWriteFault), prevMatch_(std::move(g_injectedWriteTarget)) {
    g_injectedWriteFault = fault;
    g_injectedWriteTarget = std::move(targetMatch);
}

ScopedAtomicWriteFault::~ScopedAtomicWriteFault() {
    g_injectedWriteFault = prevFault_;
    g_injectedWriteTarget = std::move(prevMatch_);
}

ScopedRollbackFailureFault::ScopedRollbackFailureFault(std::optional<std::filesystem::path> targetMatch)
    : prevEnabled_(g_injectedRollbackFail), prevMatch_(std::move(g_injectedRollbackTarget)) {
    g_injectedRollbackFail = true;
    g_injectedRollbackTarget = std::move(targetMatch);
}

ScopedRollbackFailureFault::~ScopedRollbackFailureFault() {
    g_injectedRollbackFail = prevEnabled_;
    g_injectedRollbackTarget = std::move(prevMatch_);
}

ScopedDirEnumFault::ScopedDirEnumFault(DirEnumFaultMode mode,
                                       std::optional<std::filesystem::path> dirMatch,
                                       std::size_t targetStep)
    : prevMode_(g_injectedDirFault),
      prevMatch_(std::move(g_injectedDirTarget)),
      prevStep_(g_injectedDirStep) {
    g_injectedDirFault = mode;
    g_injectedDirTarget = std::move(dirMatch);
    g_injectedDirStep = targetStep;
}

ScopedDirEnumFault::~ScopedDirEnumFault() {
    g_injectedDirFault = prevMode_;
    g_injectedDirTarget = std::move(prevMatch_);
    g_injectedDirStep = prevStep_;
}

ScopedTransactionSyncHook::ScopedTransactionSyncHook(Callback cb)
    : prevCallback_(std::move(g_txSyncCallback)) {
    g_txSyncCallback = std::move(cb);
}

ScopedTransactionSyncHook::~ScopedTransactionSyncHook() {
    g_txSyncCallback = std::move(prevCallback_);
}

namespace detail {

void notifyTransactionSyncPoint(TransactionSyncPoint point, const std::filesystem::path& targetPath) {
    if (g_txSyncCallback) {
        g_txSyncCallback(point, targetPath);
    }
}

AtomicWriteFault queryInjectedAtomicWriteFault(const std::filesystem::path& targetPath) {
    if (g_injectedWriteFault == AtomicWriteFault::None) return AtomicWriteFault::None;
    return matchesTargetPath(targetPath, g_injectedWriteTarget) ? g_injectedWriteFault : AtomicWriteFault::None;
}

bool queryInjectedRollbackFailure(const std::filesystem::path& targetPath) {
    if (g_injectedWriteFault == AtomicWriteFault::RollbackFailure &&
        matchesTargetPath(targetPath, g_injectedWriteTarget)) {
        return true;
    }
    if (g_injectedRollbackFail && matchesTargetPath(targetPath, g_injectedRollbackTarget)) {
        return true;
    }
    return false;
}

bool queryInjectedDirEnumStartFault(const std::filesystem::path& dirPath, std::error_code& ecOut) {
    if (g_injectedDirFault != DirEnumFaultMode::StartFailure) return false;
    if (!matchesTargetPath(dirPath, g_injectedDirTarget)) return false;
    ecOut = std::make_error_code(std::errc::permission_denied);
    return true;
}

bool queryInjectedDirEnumIncrementFault(const std::filesystem::path& dirPath,
                                        std::size_t completedEntries,
                                        bool iteratorReachedEnd,
                                        std::error_code& ecOut) {
    if (g_injectedDirFault == DirEnumFaultMode::None ||
        g_injectedDirFault == DirEnumFaultMode::StartFailure) {
        return false;
    }
    if (!matchesTargetPath(dirPath, g_injectedDirTarget)) return false;
    if (g_injectedDirFault == DirEnumFaultMode::FailAfterStep && completedEntries == g_injectedDirStep) {
        ecOut = std::make_error_code(std::errc::io_error);
        return true;
    }
    if (g_injectedDirFault == DirEnumFaultMode::FailOnLastIncrement && iteratorReachedEnd) {
        ecOut = std::make_error_code(std::errc::io_error);
        return true;
    }
    return false;
}

} // namespace detail
} // namespace fpga::core
