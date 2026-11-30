// Stage 1 of ZGY support (COPILOT 72): a stand-alone check of the OpenZGY
// dependency. Opens a .zgy, prints its metadata, reads a trace, an inline,
// a crossline and a slice (timed), and -- given the same cube as SEG-Y,
// inline-major -- compares every trace (max |diff|, RMS diff) to catch
// transposed or reversed axes, wrong spacing or amplitude scaling.
//
//   zgyprobe cube.zgy [cube.sgy]
#include "api.h"

#include "segy_decode.h"
#include "segy_format.h"
#include "segy_mmap.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {
double msSince(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}
const char* typeName(OpenZGY::SampleDataType t) {
    switch (t) {
    case OpenZGY::SampleDataType::int8: return "int8";
    case OpenZGY::SampleDataType::int16: return "int16";
    case OpenZGY::SampleDataType::float32: return "float32";
    default: return "unknown";
    }
}
const char* dimName(OpenZGY::UnitDimension d) {
    switch (d) {
    case OpenZGY::UnitDimension::time: return "time";
    case OpenZGY::UnitDimension::length: return "length";
    case OpenZGY::UnitDimension::arcangle: return "arcangle";
    default: return "unknown";
    }
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: zgyprobe cube.zgy [cube.sgy]\n");
        return 2;
    }
    std::shared_ptr<OpenZGY::IZgyReader> reader;
    auto t0 = std::chrono::steady_clock::now();
    try {
        reader = OpenZGY::IZgyReader::open(argv[1]);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Unable to open ZGY file:\n%s\nOpenZGY reported: %s\n", argv[1], e.what());
        return 1;
    }
    const double openMs = msSince(t0);
    const OpenZGY::IZgyReader::size3i_t n = reader->size();
    const auto a0 = reader->annotstart();
    const auto ai = reader->annotinc();
    std::printf("Format        ZGY (opened in %.1f ms)\n", openMs);
    std::printf("Dimensions    %lld x %lld x %lld (inline x crossline x samples)\n", (long long)n[0], (long long)n[1],
                (long long)n[2]);
    std::printf("Inline        %g - %g step %g\n", a0[0], a0[0] + ai[0] * (n[0] - 1), ai[0]);
    std::printf("Crossline     %g - %g step %g\n", a0[1], a0[1] + ai[1] * (n[1] - 1), ai[1]);
    std::printf("Vertical      %s, start %g, step %g %s (factor to SI %g)\n", dimName(reader->zunitdim()),
                reader->zstart(), reader->zinc(), reader->zunitname().c_str(), reader->zunitfactor());
    std::printf("Samples       %s, %d LOD levels, brick %lld^3\n", typeName(reader->datatype()), reader->nlods(),
                (long long)reader->bricksize()[0]);
    const auto range = reader->datarange();
    std::printf("Data range    %g .. %g\n", range[0], range[1]);
    const auto corners = reader->corners();
    for (int c = 0; c < 4; ++c) std::printf("Corner %d      %.2f, %.2f\n", c, corners[c][0], corners[c][1]);

    try {
        // Timed reads: one trace, the middle inline, crossline and slice.
        std::vector<float> buf;
        auto timed = [&](const char* what, OpenZGY::IZgyReader::size3i_t start, OpenZGY::IZgyReader::size3i_t size) {
            buf.assign(size_t(size[0] * size[1] * size[2]), 0.0f);
            auto t = std::chrono::steady_clock::now();
            reader->read(start, size, buf.data());
            double sum = 0.0;
            for (float v : buf) sum += double(v) * double(v);
            std::printf("%-13s %8.2f ms  %zu samples  rms %.6g\n", what, msSince(t), buf.size(),
                        std::sqrt(sum / std::max<size_t>(1, buf.size())));
        };
        timed("Trace", {n[0] / 2, n[1] / 2, 0}, {1, 1, n[2]});
        timed("Inline", {n[0] / 2, 0, 0}, {1, n[1], n[2]});
        timed("Inline again", {n[0] / 2, 0, 0}, {1, n[1], n[2]});
        timed("Crossline", {0, n[1] / 2, 0}, {n[0], 1, n[2]});
        timed("Slice", {0, 0, n[2] / 2}, {n[0], n[1], 1});
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Read failed: %s\n", e.what());
        return 1;
    }

    if (argc < 3) return 0;
    if (argc >= 4 && std::string(argv[2]) == "--sgytime") {
        // The same reads from an inline-major SEG-Y holding this cube in its
        // first ni x nj traces (TraceLab's own access: mapped file + decode).
        segy::MappedFile f;
        std::string e;
        if (!f.open(argv[3], &e)) {
            std::fprintf(stderr, "%s\n", e.c_str());
            return 1;
        }
        const segy::BinaryHeader h = segy::parseBinaryHeader(f.data() + segy::kTextHeaderSize);
        const size_t st = segy::kTraceHeaderSize + size_t(h.samplesPerTrace) * size_t(segy::sampleFormatSizeBytes(h.formatCode));
        std::vector<float> out, tr(static_cast<size_t>(h.samplesPerTrace));
        auto traceAt = [&](int64_t il, int64_t xl) {
            const uint8_t* base = f.data() + segy::kHeaderTotalSize + size_t(il * n[1] + xl) * st;
            segy::decodeSamples(base + segy::kTraceHeaderSize, tr.data(), tr.size(), h.formatCode);
        };
        auto t = std::chrono::steady_clock::now();
        traceAt(n[0] / 2, n[1] / 2);
        std::printf("SEG-Y trace     %8.2f ms\n", msSince(t));
        t = std::chrono::steady_clock::now();
        for (int64_t xl = 0; xl < n[1]; ++xl) traceAt(n[0] / 2 + 1, xl);
        std::printf("SEG-Y inline    %8.2f ms\n", msSince(t));
        t = std::chrono::steady_clock::now();
        for (int64_t il = 0; il < n[0]; ++il) traceAt(il, n[1] / 2 + 1);
        std::printf("SEG-Y crossline %8.2f ms\n", msSince(t));
        t = std::chrono::steady_clock::now();
        double acc = 0.0;
        for (int64_t il = 0; il < n[0]; ++il) {
            for (int64_t xl = 0; xl < n[1]; ++xl) {
                // One sample per trace: the slice touches every trace.
                const uint8_t* base = f.data() + segy::kHeaderTotalSize + size_t(il * n[1] + xl) * st;
                float v;
                segy::decodeSamples(base + segy::kTraceHeaderSize + size_t(n[2] / 2) * size_t(segy::sampleFormatSizeBytes(h.formatCode)), &v, 1, h.formatCode);
                acc += v;
            }
        }
        std::printf("SEG-Y slice     %8.2f ms (%g)\n", msSince(t), acc);
        return 0;
    }
    // Cross-check: trace (il, xl) of the ZGY against SEG-Y trace il * nxl + xl.
    segy::MappedFile sgy;
    std::string err;
    if (!sgy.open(argv[2], &err)) {
        std::fprintf(stderr, "SEG-Y: %s\n", err.c_str());
        return 1;
    }
    const segy::BinaryHeader bh = segy::parseBinaryHeader(sgy.data() + segy::kTextHeaderSize);
    const size_t stride = segy::kTraceHeaderSize + size_t(bh.samplesPerTrace) * size_t(segy::sampleFormatSizeBytes(bh.formatCode));
    const int64_t traces = int64_t((sgy.size() - segy::kHeaderTotalSize) / stride);
    std::printf("SEG-Y         %lld traces, %d samples, format %d, %d us\n", (long long)traces, bh.samplesPerTrace,
                bh.formatCode, bh.sampleIntervalUs);
    if (traces != n[0] * n[1] || bh.samplesPerTrace != n[2]) {
        std::printf("Cross-check   sizes differ: not compared\n");
        return 1;
    }
    std::vector<float> zgyCube(static_cast<size_t>(n[0] * n[1] * n[2]));
    reader->read({0, 0, 0}, n, zgyCube.data());
    std::vector<float> sgyTrace(static_cast<size_t>(n[2]));
    double maxDiff = 0.0, sumSq = 0.0, peak = 0.0;
    int badHeaders = 0;
    for (int64_t il = 0; il < n[0]; ++il) {
        for (int64_t xl = 0; xl < n[1]; ++xl) {
            const uint8_t* base = sgy.data() + segy::kHeaderTotalSize + size_t(il * n[1] + xl) * stride;
            // The SEG-Y's own inline/crossline numbers (bytes 189, 193) must
            // match the ZGY's annotation.
            if (segy::readI32BE(base + 188) != int(std::lround(a0[0] + ai[0] * il)) ||
                segy::readI32BE(base + 192) != int(std::lround(a0[1] + ai[1] * xl))) {
                ++badHeaders;
            }
            segy::decodeSamples(base + segy::kTraceHeaderSize, sgyTrace.data(), sgyTrace.size(), bh.formatCode);
            const float* z = zgyCube.data() + size_t((il * n[1] + xl) * n[2]);
            for (int64_t k = 0; k < n[2]; ++k) {
                const double d = double(z[k]) - double(sgyTrace[size_t(k)]);
                maxDiff = std::max(maxDiff, std::fabs(d));
                sumSq += d * d;
                peak = std::max(peak, std::fabs(double(sgyTrace[size_t(k)])));
            }
        }
    }
    std::printf("Cross-check   max |diff| %.6g, RMS diff %.6g, peak %.6g, inline/crossline mismatches %d\n", maxDiff,
                std::sqrt(sumSq / double(zgyCube.size())), peak, badHeaders);
    return 0;
}
