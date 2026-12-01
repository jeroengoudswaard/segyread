#include "loader.h"

#include <cmath>
#include <fstream>
#ifdef SEGY_HAVE_ZGY
#include "zgy_volume.h"
#endif
#include "header_fields.h"

namespace segy {

bool isZgyFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    char magic[4] = {};
    if (!in.read(magic, 4)) return false;
    return (magic[0] == 'V' && (magic[1] == 'B' || magic[1] == 'C') && magic[2] == 'S' && magic[3] == 0);
}

namespace {
LoadResult loadZgyFile(const std::filesystem::path& path, ThreadPool& pool, const ProgressFn& onProgress) {
    LoadResult result;
#ifdef SEGY_HAVE_ZGY
    std::string error;
    std::shared_ptr<ZgyVolume> v = ZgyVolume::open(path.string(), &error);
    if (!v) {
        result.error = error;
        return result;
    }
    const ZgyInfo& in = v->info();
    if (in.samples > 32767) {
        result.error = "The ZGY volume has " + std::to_string(in.samples) + " samples per trace; TraceLab reads at most 32767.";
        return result;
    }
    // TraceLab's sample interval: us for time in ms, mm for depth in m
    // (the same convention as a depth SEG-Y); an unknown unit keeps the
    // stored number (shown as ms, with a note in the dataset's info).
    const double toMs = in.domain == ZgyInfo::Domain::Time ? in.zToSI * 1000.0 : 1.0;
    const double toM = in.domain == ZgyInfo::Domain::Depth ? in.zToSI : 1.0;
    const double step = in.domain == ZgyInfo::Domain::Depth ? in.zStep * toM : in.zStep * toMs;
    const long interval = std::lround(step * 1000.0);
    if (interval <= 0 || interval > 32767) {
        result.error = "The ZGY volume's vertical step (" + std::to_string(in.zStep) + " " + in.zUnit +
                       ") can't be shown by TraceLab.";
        return result;
    }
    result.binHeader.samplesPerTrace = int16_t(in.samples);
    result.binHeader.sampleIntervalUs = int16_t(interval);
    result.binHeader.formatCode = kIeeeFloat32; // samples arrive as float
    result.binHeader.segyRevision = 0;
    result.traceCount = v->traceCount();
    result.traceStrideBytes = 0;
    BuildParams bp;
    bp.traceCount = result.traceCount;
    bp.samplesPerTrace = int(in.samples);
    bp.formatCode = kIeeeFloat32;
    bp.blockFactor = 4;
    bp.source = v.get();
    bp.gridCrosslines = in.crosslines;
    bp.gridBrick = 64;
    result.pyramid = buildPyramid(bp, pool, onProgress);
    result.zgy = std::move(v);
    result.ok = true;
#else
    (void)pool;
    (void)onProgress;
    result.error = "This TraceLab was built without ZGY support: " + path.string();
#endif
    return result;
}
} // namespace

LoadResult loadSegyFile(const std::filesystem::path& path, ThreadPool& pool, const ProgressFn& onProgress) {
    if (isZgyFile(path)) return loadZgyFile(path, pool, onProgress);
    LoadResult result;

    std::string error;
    if (!result.file.open(path, &error)) {
        result.error = "Could not open file: " + error;
        return result;
    }
    if (result.file.size() < kHeaderTotalSize) {
        result.error = "File is smaller than a SEG-Y header (3600 bytes).";
        return result;
    }

    // Rev 2 layouts this direct path does not read (extended text headers,
    // another data start) go through File > Open with Analysis instead.
    const SegyLayout layout = analyseLayout(result.file.data(), result.file.size());
    if (!layout.layoutSupported) {
        result.error = "The traces cannot be read: " + layout.reason + ". File > Open with Analysis shows the headers.";
        return result;
    }
    if (layout.dataStart != kHeaderTotalSize) {
        result.error = "The traces start at byte " + std::to_string(layout.dataStart) +
                       " (extended text headers): use File > Open with Analysis to read this file.";
        return result;
    }

    BinaryHeader bh = parseBinaryHeader(result.file.data() + kTextHeaderSize);
    if (bh.samplesPerTrace <= 0) {
        result.error = "Binary header reports zero samples per trace.";
        return result;
    }
    if (!isSampleFormatSupported(bh.formatCode)) {
        result.error = "Sample format code " + std::to_string(bh.formatCode) +
                       " cannot be decoded (or the file is little-endian). File > Open with Analysis shows its headers.";
        return result;
    }

    size_t traceStride = kTraceHeaderSize + size_t(bh.samplesPerTrace) * size_t(sampleFormatSizeBytes(bh.formatCode));
    int64_t traceCount = int64_t((result.file.size() - kHeaderTotalSize) / traceStride);
    if (traceCount <= 0) {
        result.error = "File contains no complete traces.";
        return result;
    }

    BuildParams bp;
    bp.fileBase = result.file.data();
    bp.fileSize = result.file.size();
    bp.traceCount = traceCount;
    bp.samplesPerTrace = bh.samplesPerTrace;
    bp.formatCode = bh.formatCode;
    bp.traceStrideBytes = traceStride;
    bp.blockFactor = 4;

    result.pyramid = buildPyramid(bp, pool, onProgress);
    result.binHeader = bh;
    result.traceCount = traceCount;
    result.traceStrideBytes = traceStride;
    result.ok = true;
    return result;
}

} // namespace segy
