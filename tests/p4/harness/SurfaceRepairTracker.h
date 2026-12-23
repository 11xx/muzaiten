#pragma once

#include <cstdint>
#include <optional>

namespace muzaiten::p4 {

// Non-pixel in-process contract stub for I16 (surface-grounded incremental repair).
// Tracks whether the submitted surface base epoch is known or invalidated across
// bypass, resize/recreate, device loss, skipped/unsubmitted frame, and manifest
// rebase transitions. Full GPU/CPU pixel containment (changed(ref[base], ref[N])
// subseteq damage[N]) is explicitly deferred to Umber P9.
class SurfaceRepairTracker final {
public:
    static constexpr bool kNonPixelContractStubPendingUmberP9 = true;

    struct FramePlan {
        bool fullRepairRequired = true;
        std::optional<std::uint64_t> submittedBaseEpoch;
    };

    std::optional<std::uint64_t> submittedBaseEpoch() const noexcept { return m_submittedBaseEpoch; }
    bool requireFullRepair() const noexcept { return m_requireFullRepair || !m_submittedBaseEpoch.has_value(); }

    FramePlan planFrame(std::uint64_t nextEpoch, bool incrementalDamageProvided) const noexcept
    {
        (void)nextEpoch;
        const bool full = requireFullRepair() || !incrementalDamageProvided;
        return {full, m_submittedBaseEpoch};
    }

    void commitSubmittedFrame(std::uint64_t epoch) noexcept
    {
        m_submittedBaseEpoch = epoch;
        m_requireFullRepair = false;
    }

    void noteDirectPathBypass() noexcept { invalidateBase(); }
    void noteSurfaceResizeOrRecreate() noexcept { invalidateBase(); }
    void noteDeviceLoss() noexcept { invalidateBase(); }
    void noteSkippedUnsubmittedFrame() noexcept { invalidateBase(); }
    void noteManifestRebase(std::uint64_t /*newBaseEpoch*/) noexcept { invalidateBase(); }

private:
    void invalidateBase() noexcept
    {
        m_submittedBaseEpoch.reset();
        m_requireFullRepair = true;
    }

    std::optional<std::uint64_t> m_submittedBaseEpoch;
    bool m_requireFullRepair = true;
};

} // namespace muzaiten::p4
