#pragma once
#include <cstdint>

namespace ervr {
struct Dx12Frame;

struct AmdFrameGenProbeStats {
    uint64_t generatedPairs;
    bool enabled;
    bool failed;
};

// Runs the AMD backend on real stereo colors. The headset still submits real pairs.
void AmdFrameGenProbeToggle();
AmdFrameGenProbeStats AmdFrameGenProbeGetStats();
void AmdFrameGenProbePresent(bool replayMode);
bool AmdFrameGenProbeLeft(const Dx12Frame& frame);
void AmdFrameGenProbeRight(const Dx12Frame& frame, bool haveLeft, bool haveRealPair, float fovY);
void AmdFrameGenProbeRelease();
} // namespace ervr
