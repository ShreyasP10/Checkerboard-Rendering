#include "cbr/jitter_manager.h"
#include <cmath>
#include "cbr/config.h"
#include "cbr/logger.h"
#include "cbr/reconstruction_pass.h"
#include "cbr/render_target_manager.h"

// LOCK HIERARCHY:
//   Level 1: ConfigManager::m_mutex
//   Level 2: JitterManager::m_mutex
//   Level 3: Logger::m_mutex
// ConfigManager mutex must NEVER be acquired while holding JitterManager::m_mutex.
// All configuration lookups occur strictly outside of JitterManager::m_mutex lock scopes.

namespace cbr {

namespace {

std::pair<float, float> ComputeOffsetWithSign(const JitterOffset& jitter, bool isVulkan, int32_t projectionJitterSign) {
    const float sign = (projectionJitterSign < 0) ? -1.0f : 1.0f;
    const float jitterNdcX = sign * (2.0f * jitter.x);
    float jitterNdcY = sign * (2.0f * jitter.y);
    if (isVulkan) {
        jitterNdcY = -jitterNdcY;
    }
    return { jitterNdcX, jitterNdcY };
}

} // namespace

JitterManager& JitterManager::Get() {
    static JitterManager instance;
    return instance;
}

void JitterManager::Initialize(uint32_t targetWidth, uint32_t targetHeight) {
    const auto config = ConfigManager::Get().GetConfig();
    const float dir = (config.jitterDirection < 0) ? -1.0f : 1.0f;
    const uint32_t validW = (targetWidth > 0) ? targetWidth : 3840;
    const uint32_t validH = (targetHeight > 0) ? targetHeight : 2160;
    const float pixelWidth = 1.0f / static_cast<float>(validW);
    const JitterOffset phase1Jitter{ dir * pixelWidth, 0.0f };
    const auto vkOffset = ComputeOffsetWithSign(phase1Jitter, true, config.projectionJitterSign);
    const auto dxOffset = ComputeOffsetWithSign(phase1Jitter, false, config.projectionJitterSign);

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_targetWidth = validW;
        m_targetHeight = validH;
        m_currentJitter = { 0.0f, 0.0f };
        m_previousJitter = { 0.0f, 0.0f };
        m_lastUpdatedFrame = 0;
        m_hasUpdatedFrame = false;
        m_lastProj0 = 0.0f;
        m_trackedProjMatrix = nullptr;
        m_baseProjOffset = { 0.0f, 0.0f };
        m_expectedJitteredProj = { 0.0f, 0.0f };
        m_lastAppliedOffset = { 0.0f, 0.0f };
        m_lastAppliedFrame = 0;
        m_hasAppliedToTracked = false;
        m_hasAppliedFrame = false;

        m_cachedProjectionOffsetVk[0] = { 0.0f, 0.0f };
        m_cachedProjectionOffsetDx[0] = { 0.0f, 0.0f };
        m_cachedProjectionOffsetVk[1] = vkOffset;
        m_cachedProjectionOffsetDx[1] = dxOffset;
    }
    CBR_LOG_INFO("JitterManager initialized with target resolution: %ux%u", validW, validH);
}

void JitterManager::Update(uint32_t frameIndex) {
    // JitterScale is intentionally ignored: 2x MSAA checkerboard coverage
    // requires exactly one full-resolution pixel shift. See config warning.
    const auto config = ConfigManager::Get().GetConfig();
    const float dir = (config.jitterDirection < 0) ? -1.0f : 1.0f;

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_hasUpdatedFrame || m_lastUpdatedFrame != frameIndex) {
        m_previousJitter = m_currentJitter;
        m_lastUpdatedFrame = frameIndex;
        m_hasUpdatedFrame = true;
        m_hasAppliedFrame = false;
    }

    // 2-phase checkerboard jitter sequence:
    // Strategy B (VK_EXT_sample_locations) uses a stationary grid with hardware sample positions,
    // so viewport/projection jitter must be zeroed unless falling back to Strategy A.
    if (config.samplingStrategy == SamplingStrategy::StrategyB &&
        !ReconstructionPass::Get().IsForcingStrategyA()) {
        m_cachedProjectionOffsetVk[0] = { 0.0f, 0.0f };
        m_cachedProjectionOffsetDx[0] = { 0.0f, 0.0f };
        m_cachedProjectionOffsetVk[1] = { 0.0f, 0.0f };
        m_cachedProjectionOffsetDx[1] = { 0.0f, 0.0f };
        m_previousJitter.x = 0.0f; // A->B switch: no phantom delta on the next frame
        m_previousJitter.y = 0.0f;
        m_currentJitter.x = 0.0f;
        m_currentJitter.y = 0.0f;
        return;
    }

    // Even frames are unjittered (samples land on pixel centres).
    // Odd frames are shifted horizontally by exactly one full-resolution pixel (shiftDirection * pixelWidth),
    // giving 100% 4-quadrant geometric coverage across two frames with standard 2x MSAA sample locations.
    const float pixelWidth = 1.0f / static_cast<float>(m_targetWidth);
    const JitterOffset phase1Jitter{ dir * pixelWidth, 0.0f };

    m_cachedProjectionOffsetVk[0] = { 0.0f, 0.0f };
    m_cachedProjectionOffsetDx[0] = { 0.0f, 0.0f };
    m_cachedProjectionOffsetVk[1] = ComputeOffsetWithSign(phase1Jitter, true, config.projectionJitterSign);
    m_cachedProjectionOffsetDx[1] = ComputeOffsetWithSign(phase1Jitter, false, config.projectionJitterSign);

    if (frameIndex & 1u) {
        m_currentJitter.x = dir * pixelWidth;
        m_currentJitter.y = 0.0f;
    } else {
        m_currentJitter.x = 0.0f;
        m_currentJitter.y = 0.0f;
    }
}

float JitterManager::GetQuarterViewportShiftX(uint32_t frameIndex) const {
    const auto config = ConfigManager::Get().GetConfig();
    // Defect #39: Strategy B uses a stationary viewport (hardware sample
    // locations); mirroring Update(), never shift on top of it (A+B combined
    // double-covers 50% and uncovers 50% of pixels).
    if (config.samplingStrategy == SamplingStrategy::StrategyB &&
        !ReconstructionPass::Get().IsForcingStrategyA()) {
        return 0.0f;
    }
    const float dir = (config.jitterDirection < 0) ? -1.0f : 1.0f;
    if (!(frameIndex & 1u)) return 0.0f;
    // Odd frame shifts viewport by -0.5 * dir quarter-res px so samples land at u_target = 2*(qx + sx) + dir
    const float shift = -0.5f * dir;
    return std::round(shift * 16.0f) / 16.0f;
}

std::pair<float, float> JitterManager::ComputeProjectionOffset(const JitterOffset& jitter, bool isVulkan) const {
    const auto config = ConfigManager::Get().GetConfig();
    return ComputeOffsetWithSign(jitter, isVulkan, config.projectionJitterSign);
}

void JitterManager::ApplyJitterToProjection(float* projMatrix4x4, bool isVulkan, uint32_t frameIndex) const {
    if (!projMatrix4x4 || !std::isfinite(projMatrix4x4[8]) || !std::isfinite(projMatrix4x4[9])) return;

    const float cur0 = projMatrix4x4[0];
    const float cur8 = projMatrix4x4[8];
    const float cur9 = projMatrix4x4[9];
    bool resetHistory = false;

    {
        std::lock_guard<std::mutex> lock(m_mutex);

        // Detect rapid FOV changes (e.g. scoping / sniper zoom > 5 degrees per frame).
        // Defect #41: only compare against the baseline of the SAME matrix;
        // alternating cameras must not trip the >8% test against each other.
        if (m_lastProj0Matrix == projMatrix4x4 && m_lastProj0 > 0.0f && cur0 > 0.0f) {
            const float fovDeltaRatio = std::abs(cur0 - m_lastProj0) / m_lastProj0;
            if (fovDeltaRatio > 0.08f) {
                resetHistory = true;
            }
        }
        m_lastProj0 = cur0;
        m_lastProj0Matrix = projMatrix4x4;

        const uint32_t phase = (frameIndex != 0xFFFFFFFFu) ? (frameIndex & 1u)
                             : ((m_currentJitter.x != 0.0f) ? 1u : 0u);
        const auto offset = isVulkan ? m_cachedProjectionOffsetVk[phase] : m_cachedProjectionOffsetDx[phase];

        const bool sameTrackedPtr = m_hasAppliedToTracked && (m_trackedProjMatrix == projMatrix4x4);
        const bool stillHasExpectedJitter = sameTrackedPtr &&
            (std::fabs(cur8 - m_expectedJitteredProj.first) <= 1e-6f) &&
            (std::fabs(cur9 - m_expectedJitteredProj.second) <= 1e-6f);

        // For symmetric camera frustums (where base proj[8] and proj[9] are near 0.0), overwrite
        // with the exact CBR subpixel offset rather than adding to the host engine's internal Halton TAA jitter.
        // Adding CBR jitter onto unknown Halton offsets causes double-jittering and shifts samples
        // off the exact (0.25, 0.25) and (0.75, 0.75) pixel centers required by MapPixelToSample.
        float baseX = (std::fabs(cur8) < 0.015f) ? 0.0f : cur8;
        float baseY = (std::fabs(cur9) < 0.015f) ? 0.0f : cur9;
        bool alreadyApplied = false;
        if (stillHasExpectedJitter) {
            // Same persistent matrix still holds our previous jitter: reuse its cached unjittered base.
            baseX = m_baseProjOffset.first;
            baseY = m_baseProjOffset.second;

            const bool sameFrame = !m_hasUpdatedFrame || (m_hasAppliedFrame && m_lastAppliedFrame == m_lastUpdatedFrame);
            const bool sameOffset =
                (std::fabs(m_lastAppliedOffset.first - offset.first) <= 1e-7f) &&
                (std::fabs(m_lastAppliedOffset.second - offset.second) <= 1e-7f);
            alreadyApplied = (sameFrame && sameOffset);
        } else {
            // Either a new matrix pointer or the engine rebuilt fresh unjittered base values.
            m_trackedProjMatrix = projMatrix4x4;
            m_baseProjOffset = { baseX, baseY };
            m_hasAppliedToTracked = true;
        }

        if (!alreadyApplied) {
            const float out8 = baseX + offset.first;
            const float out9 = baseY + offset.second;
            projMatrix4x4[8] = out8;
            projMatrix4x4[9] = out9;

            m_expectedJitteredProj = { out8, out9 };
            m_lastAppliedOffset = offset;
            m_lastAppliedFrame = m_lastUpdatedFrame;
            m_hasAppliedFrame = true;
        }
    }

    if (resetHistory) {
        RenderTargetManager::Get().ResetHistory();
    }
}

void JitterManager::RemoveJitterFromProjection(float* projMatrix4x4, bool /*isVulkan*/) const {
    if (!projMatrix4x4) return;

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_hasAppliedToTracked && m_trackedProjMatrix == projMatrix4x4) {
        if ((std::fabs(projMatrix4x4[8] - m_expectedJitteredProj.first) <= 1e-6f) &&
            (std::fabs(projMatrix4x4[9] - m_expectedJitteredProj.second) <= 1e-6f)) {
            projMatrix4x4[8] = m_baseProjOffset.first;
            projMatrix4x4[9] = m_baseProjOffset.second;
        } else {
            projMatrix4x4[8] -= m_lastAppliedOffset.first;
            projMatrix4x4[9] -= m_lastAppliedOffset.second;
        }
        m_trackedProjMatrix = nullptr;
        m_hasAppliedToTracked = false;
        m_hasAppliedFrame = false;
        m_baseProjOffset = { 0.0f, 0.0f };
        m_expectedJitteredProj = { 0.0f, 0.0f };
        m_lastAppliedOffset = { 0.0f, 0.0f };
        return;
    }

    // Defect #40: this matrix was never tracked/applied — subtracting the
    // tracked matrix's offset would corrupt an uninvolved camera matrix and
    // desync tracked state. Leave it (and the applied-state) untouched.
    (void)projMatrix4x4;
}

bool JitterManager::IsProjectionJitterApplied(const float* projMatrix4x4, uint32_t frameIndex, bool isVulkan) const {
    if (!projMatrix4x4) return false;

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_hasAppliedToTracked || !m_hasAppliedFrame || m_trackedProjMatrix != projMatrix4x4) {
        return false;
    }
    if (m_hasUpdatedFrame && (m_lastUpdatedFrame != frameIndex || m_lastAppliedFrame != frameIndex)) {
        return false;
    }
    const uint32_t phase = (frameIndex & 1u); // caller-supplied frame, never stale m_currentJitter
    const auto expectedOffset = isVulkan ? m_cachedProjectionOffsetVk[phase] : m_cachedProjectionOffsetDx[phase];
    if ((std::fabs(m_lastAppliedOffset.first - expectedOffset.first) > 1e-7f) ||
        (std::fabs(m_lastAppliedOffset.second - expectedOffset.second) > 1e-7f)) {
        return false;
    }
    return (std::fabs(projMatrix4x4[8] - m_expectedJitteredProj.first) <= 1e-6f) &&
           (std::fabs(projMatrix4x4[9] - m_expectedJitteredProj.second) <= 1e-6f);
}

void JitterManager::SetProjectionJitter(float* outMatrix4x4, const float* inUnjitteredMatrix4x4, bool isVulkan, uint32_t frameIndex) const {
    if (!outMatrix4x4 || !inUnjitteredMatrix4x4) return;

    // Defect #43: hold m_mutex across offset selection + copy + modify so a
    // concurrent ApplyJitterToProjection cannot interleave on the same
    // buffer and double-apply. (This helper stays stateless by design: it
    // does not mark applied-state; callers must not feed its output back
    // into ApplyJitterToProjection as a fresh base.)
    std::lock_guard<std::mutex> lock(m_mutex);
    const uint32_t phase = (frameIndex != 0xFFFFFFFFu) ? (frameIndex & 1u)
                         : ((m_currentJitter.x != 0.0f) ? 1u : 0u);
    const auto offset = isVulkan ? m_cachedProjectionOffsetVk[phase] : m_cachedProjectionOffsetDx[phase];

    if (outMatrix4x4 != inUnjitteredMatrix4x4) {
        for (int i = 0; i < 16; ++i) {
            outMatrix4x4[i] = inUnjitteredMatrix4x4[i];
        }
    }

    float baseIn8 = (std::fabs(inUnjitteredMatrix4x4[8]) < 0.015f) ? 0.0f : inUnjitteredMatrix4x4[8];
    float baseIn9 = (std::fabs(inUnjitteredMatrix4x4[9]) < 0.015f) ? 0.0f : inUnjitteredMatrix4x4[9];
    // Defect #43 (double-apply guard): if the input IS the tracked matrix
    // and still carries our previously applied jitter, base the result on
    // the cached unjittered offset instead of adding the new offset on top
    // of the old one. For in-place calls also refresh the applied-offset
    // bookkeeping so a later Apply/Remove subtracts the correct offset.
    bool trackedReapply = false;
    if (m_hasAppliedToTracked && m_trackedProjMatrix == inUnjitteredMatrix4x4 &&
        (std::fabs(inUnjitteredMatrix4x4[8] - m_expectedJitteredProj.first) <= 1e-6f) &&
        (std::fabs(inUnjitteredMatrix4x4[9] - m_expectedJitteredProj.second) <= 1e-6f)) {
        baseIn8 = m_baseProjOffset.first;
        baseIn9 = m_baseProjOffset.second;
        trackedReapply = (outMatrix4x4 == inUnjitteredMatrix4x4);
    }
    outMatrix4x4[8] = baseIn8 + offset.first;
    outMatrix4x4[9] = baseIn9 + offset.second;
    if (trackedReapply) {
        m_lastAppliedOffset = offset;
        m_expectedJitteredProj = { outMatrix4x4[8], outMatrix4x4[9] };
    }
}

} // namespace cbr
