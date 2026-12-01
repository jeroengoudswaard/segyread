// A ZGY volume, read lazily with OpenZGY (COPILOT 72): its geometry and
// samples, never the whole cube in memory. As a TraceSource its traces are
// in inline order -- trace t is inline index t / crosslines, crossline
// index t % crosslines -- so TraceLab shows it like an inline-sorted 3D
// SEG-Y. Whole inlines, crosslines, slices and subvolumes come straight
// from OpenZGY. Trace samples are read as brick columns -- 64 inlines x 64
// crosslines x every sample, one OpenZGY call (which decompresses in
// parallel) -- through a small LRU cache with a byte budget, never the
// cube, at the resolution level asked for.
// Qt-free; tested in segytest (testZgyVolume) on cubes it writes itself.
#pragma once
#include "segy_tracesource.h"

#include <array>
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace OpenZGY {
class IZgyReader;
}

namespace segy {

struct ZgyInfo {
    int64_t inlines = 0, crosslines = 0, samples = 0; // array sizes
    double inlineStart = 0, inlineStep = 1;           // inline number of index 0, and its step
    double crosslineStart = 0, crosslineStep = 1;
    double zStart = 0, zStep = 0;      // vertical, in zUnit
    enum class Domain { Unknown, Time, Depth } domain = Domain::Unknown;
    std::string zUnit;                 // as stored ("ms", "m", or empty)
    double zToSI = 1.0;                // multiply to get seconds or metres
    std::string sampleType;            // "int8", "int16" or "float32"
    float rangeLow = 0, rangeHigh = 0; // stored data range
    std::array<std::array<double, 2>, 4> corners{}; // world X,Y of (0,0), (last il,0), (0,last xl), (last il,last xl)
    int levels = 1;                    // resolution levels (1 = full only)
    std::string error;                 // set when opening failed
};

class ZgyVolume : public TraceSource {
public:
    // Opens `path`; null with `*error` set ("Unable to open ZGY file ...
    // OpenZGY reported: ...") when it can't.
    static std::shared_ptr<ZgyVolume> open(const std::string& path, std::string* error);
    ~ZgyVolume() override;

    const ZgyInfo& info() const { return info_; }
    int64_t traceCount() const override { return info_.inlines * info_.crosslines; }
    int samplesPerTrace() const override { return int(info_.samples); }
    void read(int64_t trace, int s0, int count, float* out, int lod = 0) const override;

    // Index <-> annotation; world X,Y of an (inline, crossline) index.
    double inlineNumber(int64_t i) const { return info_.inlineStart + info_.inlineStep * double(i); }
    double crosslineNumber(int64_t j) const { return info_.crosslineStart + info_.crosslineStep * double(j); }
    void worldXY(int64_t i, int64_t j, double* x, double* y) const;

    // Whole sections, full resolution, row-major with the vertical fastest:
    // inline i -> crosslines x samples, crossline j -> inlines x samples,
    // slice k -> inlines x crosslines. False (with `*error`) when out of range.
    bool readInline(int64_t i, std::vector<float>& out, std::string* error) const;
    bool readCrossline(int64_t j, std::vector<float>& out, std::string* error) const;
    bool readSlice(int64_t k, std::vector<float>& out, std::string* error) const;
    bool readSubvolume(const std::array<int64_t, 3>& start, const std::array<int64_t, 3>& size, float* out,
                       std::string* error) const;

    // Cache budget in bytes (default 1 GiB, at least 8 columns); brick
    // columns read so far.
    void setCacheBudget(size_t bytes);
    int64_t bricksRead() const;

private:
    ZgyVolume() = default;
    struct Column {
        std::vector<float> data; // 64 x 64 x samples (padded to 64), vertical fastest
        int64_t samples = 0;     // per trace in `data`
    };
    std::shared_ptr<const Column> column(int lod, int64_t bi, int64_t bj) const;

    std::shared_ptr<OpenZGY::IZgyReader> reader_;
    ZgyInfo info_;
    mutable std::mutex mutex_;
    using Key = std::array<int64_t, 3>; // lod, bi, bj
    mutable std::list<Key> lru_;        // most recent first
    mutable std::map<Key, std::pair<std::shared_ptr<const Column>, std::list<Key>::iterator>> cache_;
    mutable size_t cachedBytes_ = 0;
    size_t budget_ = size_t(1) << 30;
    mutable int64_t bricksRead_ = 0;
};

} // namespace segy
