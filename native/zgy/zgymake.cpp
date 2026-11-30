// Test-data maker for ZGY support (COPILOT 72): writes the first ni x nj
// traces of an inline-major SEG-Y as a ZGY cube with OpenZGY, so the same
// data exists in both formats for cross-checks and timing. Not shipped.
//
//   zgymake in.sgy out.zgy ni nj [zfp-snr]
#include "api.h"

#include "segy_decode.h"
#include "segy_format.h"
#include "segy_mmap.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 5) {
        std::fprintf(stderr, "usage: zgymake in.sgy out.zgy ni nj [zfp-snr]\n");
        return 2;
    }
    segy::MappedFile sgy;
    std::string err;
    if (!sgy.open(argv[1], &err)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        return 1;
    }
    const segy::BinaryHeader bh = segy::parseBinaryHeader(sgy.data() + segy::kTextHeaderSize);
    const int64_t ni = std::atoll(argv[3]), nj = std::atoll(argv[4]), nk = bh.samplesPerTrace;
    const size_t stride = segy::kTraceHeaderSize + size_t(nk) * size_t(segy::sampleFormatSizeBytes(bh.formatCode));
    if (int64_t((sgy.size() - segy::kHeaderTotalSize) / stride) < ni * nj) {
        std::fprintf(stderr, "not enough traces\n");
        return 1;
    }
    OpenZGY::ZgyWriterArgs args;
    args.filename(argv[2])
        .size(ni, nj, nk)
        .datatype(OpenZGY::SampleDataType::float32)
        .ilstart(1000).ilinc(1).xlstart(1).xlinc(1)
        .zstart(0).zinc(float(bh.sampleIntervalUs) / 1000.0f)
        .zunit(OpenZGY::UnitDimension::time, "ms", 0.001)
        .corners({{{0.0, 0.0}, {12.5 * (ni - 1), 0.0}, {0.0, 12.5 * (nj - 1)}, {12.5 * (ni - 1), 12.5 * (nj - 1)}}});
    if (argc > 5) args.zfp_compressor(float(std::atof(argv[5])));
    const auto t0 = std::chrono::steady_clock::now();
    auto writer = OpenZGY::IZgyWriter::open(args);
    std::vector<float> buf;
    for (int64_t i0 = 0; i0 < ni; i0 += 64) {
        for (int64_t j0 = 0; j0 < nj; j0 += 64) {
            const int64_t bi = std::min<int64_t>(64, ni - i0), bj = std::min<int64_t>(64, nj - j0);
            buf.assign(size_t(bi * bj * nk), 0.0f);
            for (int64_t i = 0; i < bi; ++i) {
                for (int64_t j = 0; j < bj; ++j) {
                    const uint8_t* base = sgy.data() + segy::kHeaderTotalSize + size_t((i0 + i) * nj + (j0 + j)) * stride;
                    segy::decodeSamples(base + segy::kTraceHeaderSize, buf.data() + size_t((i * bj + j) * nk), size_t(nk),
                                        bh.formatCode);
                }
            }
            writer->write({i0, j0, 0}, {bi, bj, nk}, buf.data());
        }
        std::fprintf(stderr, "\rinlines %lld / %lld", (long long)std::min(ni, i0 + 64), (long long)ni);
    }
    std::fprintf(stderr, "\nfinalising (low-resolution levels)...\n");
    writer->finalize();
    writer->close();
    std::printf("wrote %s in %.1f s\n", argv[2],
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    return 0;
}
