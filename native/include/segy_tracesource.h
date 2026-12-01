// Where a dataset's samples come from when they are not SEG-Y bytes in a
// mapped file -- today a ZGY volume (viewer/zgy_volume.h). The renderer,
// wiggles, analyses and the pyramid builder read through this when a
// RenderContext/BuildParams carries one; SEG-Y keeps its direct path.
#pragma once
#include <cstdint>

namespace segy {

class TraceSource {
public:
    virtual ~TraceSource() = default;
    virtual int64_t traceCount() const = 0;
    virtual int samplesPerTrace() const = 0;
    // Samples [s0, s0 + count) of trace `trace` as float into `out`.
    // Thread-safe. `lod` >= 0 allows a coarser resolution level (each
    // level halves traces and samples; the source clamps it to what it
    // has and fills every requested sample): 0 = exact samples.
    virtual void read(int64_t trace, int s0, int count, float* out, int lod = 0) const = 0;
};

// The coarsest level a display may read: one level per halving of what
// shares a pixel, limited by the vertical (samples per pixel) so the
// section never looks blurrier than the screen.
inline int preferredLod(double tracesPerPixel, double samplesPerPixel) {
    const double detail = tracesPerPixel < 2.0 * samplesPerPixel ? tracesPerPixel : 2.0 * samplesPerPixel;
    int lod = 0;
    for (double d = detail; d >= 2.0; d /= 2.0) ++lod;
    return lod;
}

} // namespace segy
