// Minimal self-contained test harness (no external framework dependency --
// keeps the "portable, standalone" property of the rest of this project).
// Exit code is the number of failed checks (0 = success), so it plugs into
// any CI runner without extra glue.
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <fstream>
#include <iterator>
#include <limits>
#include <algorithm>
#include <random>
#include <vector>
#include <string>
#include <filesystem>

#include "segy_format.h"
#include "segy_decode.h"
#include "segy_pyramid.h"
#include "segy_select.h"
#include "segy_mmap.h"
#include "threadpool.h"
#include "synthetic_segy.h"
#include "renderer.h"
#include "header_fields.h"
#include "print_layout.h"
#include "survey_map.h"
#ifdef SEGY_HAVE_ZGY
#include "api.h"
#include "zgy_volume.h"
#endif
#include "chrome.h"
#include "axis_ticks.h"
#include "colormap.h"
#include "wiggle.h"
#include "analysis.h"
#include "segy_writer.h"
#include "amplitude.h"
#include "iirfilter.h"
#include "trace_header_defs.h"
#include "horizons.h"
#include "depth_conversion.h"
#include "processing.h"
#include <complex>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond) do { \
    ++g_checks; \
    if (!(cond)) { \
        ++g_failures; \
        std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define CHECK_NEAR(a, b, eps) do { \
    ++g_checks; \
    double _a = (a), _b = (b), _eps = (eps); \
    if (!(std::fabs(_a - _b) <= _eps)) { \
        ++g_failures; \
        std::printf("  FAIL %s:%d: %s ~= %s : %.9g vs %.9g (eps %.3g)\n", __FILE__, __LINE__, #a, #b, _a, _b, _eps); \
    } \
} while (0)

void section(const char* name) { std::printf("-- %s\n", name); }

// ---------------------------------------------------------------------
void testIbmFloatKnownValues() {
    section("IBM float: known value round-trips");
    struct Case { uint32_t bits; double expected; };
    const Case cases[] = {
        {0x00000000u, 0.0},
        {0x80000000u, -0.0},
        {0x42100000u, 16.0},            // derivation worked example (see segy_decode.cpp)
        {0xC2100000u, -16.0},
        {0x41100000u, 1.0},             // 0x100000/2^24 * 16^(65-64) = 0.0625*16 = 1.0
    };
    for (const auto& c : cases) {
        float got = segy::ibmToIeeeScalar(c.bits);
        CHECK_NEAR(got, c.expected, std::max(1e-2, std::fabs(c.expected) * 1e-4));
    }
}

void testIbmFloatRoundTripViaEncoder() {
    section("IBM float: encode-then-decode round trip over a value sweep");
    std::mt19937 rng(12345);
    std::uniform_real_distribution<double> dist(-1.0e6, 1.0e6);
    for (int i = 0; i < 20000; ++i) {
        double v = dist(rng);
        uint32_t bits = segy::test::ieeeToIbmBitsReference(v);
        float got = segy::ibmToIeeeScalar(bits);
        // IBM hex float has ~6.5 decimal digits of precision (24-bit mantissa,
        // radix 16); allow generous relative tolerance.
        double tol = std::max(1e-3, std::fabs(v) * 2e-6);
        CHECK_NEAR(got, v, tol);
    }
}

void testAvx2MatchesScalar() {
    section("AVX2 IBM decode matches scalar reference exactly");
    if (!segy::cpuSupportsAvx2()) {
        std::printf("  SKIP: AVX2 not available on this CPU\n");
        return;
    }
    std::mt19937 rng(999);
    std::uniform_real_distribution<double> dist(-5.0e5, 5.0e5);
    for (int trial = 0; trial < 50; ++trial) {
        size_t n = 1 + (rng() % 4096); // exercise both full-vector and tail paths
        std::vector<uint8_t> be(n * 4);
        std::vector<float> expected(n), actual(n);
        for (size_t i = 0; i < n; ++i) {
            double v = (i % 97 == 0) ? 0.0 : dist(rng); // sprinkle exact zeros
            uint32_t bits = segy::test::ieeeToIbmBitsReference(v);
            be[i * 4 + 0] = uint8_t(bits >> 24);
            be[i * 4 + 1] = uint8_t(bits >> 16);
            be[i * 4 + 2] = uint8_t(bits >> 8);
            be[i * 4 + 3] = uint8_t(bits);
            expected[i] = segy::ibmToIeeeScalar(bits);
        }
        segy::ibmToIeeeAvx2(be.data(), actual.data(), n);
        bool allMatch = true;
        for (size_t i = 0; i < n; ++i) {
            uint32_t eb, ab;
            std::memcpy(&eb, &expected[i], 4);
            std::memcpy(&ab, &actual[i], 4);
            if (eb != ab) { allMatch = false; break; }
        }
        CHECK(allMatch);
    }
}

void testHeaderParsing() {
    section("Binary/trace header field parsing at correct byte offsets");
    auto file = segy::test::makeSyntheticSegy(3, 10, segy::kIeeeFloat32,
                                               [](int64_t, int) { return 0.0; });
    segy::BinaryHeader bh = segy::parseBinaryHeader(file.bytes.data() + segy::kTextHeaderSize);
    CHECK(bh.samplesPerTrace == 10);
    CHECK(bh.formatCode == segy::kIeeeFloat32);
    CHECK(bh.sampleIntervalUs == 1000);

    for (int64_t t = 0; t < file.traceCount; ++t) {
        const uint8_t* traceBase = file.bytes.data() + segy::kHeaderTotalSize + size_t(t) * file.traceStrideBytes;
        segy::TraceHeader th = segy::parseTraceHeader(traceBase);
        CHECK(th.traceSequenceLine == t + 1);
        CHECK(th.traceNumber == t + 1);
    }
}

void testEbcdicDecode() {
    section("EBCDIC text header decode");
    std::vector<uint8_t> text(segy::kTextHeaderSize, 0x40); // EBCDIC space
    // "C1" line: EBCDIC 'C'=0xC3, '1'=0xF1 -> ASCII 'C','1'
    text[0] = 0xC3; text[1] = 0xF1;
    std::string decoded = segy::decodeEbcdicText(text.data());
    CHECK(decoded.size() == segy::kTextHeaderSize);
    CHECK(decoded[0] == 'C');
    CHECK(decoded[1] == '1');
    CHECK(decoded[2] == ' ');
}

void testEbcdicDecodeDetectsAlreadyAsciiHeader() {
    section("EBCDIC text header decode: auto-detects an already-ASCII header instead of mangling it");
    // Some SEG-Y writers use plain ASCII text headers despite the format's
    // EBCDIC convention -- mostly space-padded (0x20, unlike EBCDIC's 0x40)
    // with a real line of readable text at the start.
    std::string line = "C 1 CLIENT Example Co.   COMPANY Example Seismic   LINE No. 1234";
    std::vector<uint8_t> text(segy::kTextHeaderSize, ' ');
    std::memcpy(text.data(), line.data(), line.size());
    std::string decoded = segy::decodeEbcdicText(text.data());
    CHECK(decoded.size() == segy::kTextHeaderSize);
    CHECK(decoded.compare(0, line.size(), line) == 0);
    CHECK(decoded[line.size()] == ' ');
}

void testDecodeSamplesAllFormats() {
    section("decodeSamples: IEEE float32 / int32 / int16 / int8");
    {
        auto f = segy::test::makeSyntheticSegy(1, 5, segy::kIeeeFloat32,
                                                [](int64_t, int s) { return s - 2.5; });
        std::vector<float> out(5);
        const uint8_t* sampleBase = f.bytes.data() + segy::kHeaderTotalSize + segy::kTraceHeaderSize;
        segy::decodeSamples(sampleBase, out.data(), 5, segy::kIeeeFloat32);
        for (int s = 0; s < 5; ++s) CHECK_NEAR(out[s], s - 2.5, 1e-6);
    }
    {
        auto f = segy::test::makeSyntheticSegy(1, 4, segy::kInt32,
                                                [](int64_t, int s) { return (s - 2) * 1000; });
        std::vector<float> out(4);
        const uint8_t* sampleBase = f.bytes.data() + segy::kHeaderTotalSize + segy::kTraceHeaderSize;
        segy::decodeSamples(sampleBase, out.data(), 4, segy::kInt32);
        for (int s = 0; s < 4; ++s) CHECK_NEAR(out[s], (s - 2) * 1000, 1e-6);
    }
    {
        auto f = segy::test::makeSyntheticSegy(1, 4, segy::kInt16,
                                                [](int64_t, int s) { return (s - 2) * 100; });
        std::vector<float> out(4);
        const uint8_t* sampleBase = f.bytes.data() + segy::kHeaderTotalSize + segy::kTraceHeaderSize;
        segy::decodeSamples(sampleBase, out.data(), 4, segy::kInt16);
        for (int s = 0; s < 4; ++s) CHECK_NEAR(out[s], (s - 2) * 100, 1e-6);
    }
    {
        auto f = segy::test::makeSyntheticSegy(1, 4, segy::kInt8,
                                                [](int64_t, int s) { return s - 2; });
        std::vector<float> out(4);
        const uint8_t* sampleBase = f.bytes.data() + segy::kHeaderTotalSize + segy::kTraceHeaderSize;
        segy::decodeSamples(sampleBase, out.data(), 4, segy::kInt8);
        for (int s = 0; s < 4; ++s) CHECK_NEAR(out[s], s - 2, 1e-6);
    }
}

// Brute-force ground truth for a pyramid block, decoding straight from the
// synthetic file bytes independent of the production decode path's
// internals (it still calls decodeSamples, which is itself covered by the
// tests above, so this checks the *reduction* logic, not decoding).
void bruteForceBlockStats(const segy::test::SyntheticFile& f, int64_t traceStart, int64_t traceEnd,
                           int sampleStart, int sampleEnd, float* mn, float* mx, float* mean, int32_t* count) {
    float lo = std::numeric_limits<float>::infinity();
    float hi = -std::numeric_limits<float>::infinity();
    double sum = 0.0;
    int32_t cnt = 0;
    std::vector<float> buf(size_t(f.samplesPerTrace));
    for (int64_t t = traceStart; t < traceEnd; ++t) {
        const uint8_t* sampleBase = f.bytes.data() + segy::kHeaderTotalSize + size_t(t) * f.traceStrideBytes + segy::kTraceHeaderSize;
        segy::decodeSamples(sampleBase, buf.data(), size_t(f.samplesPerTrace), f.formatCode);
        for (int s = sampleStart; s < sampleEnd; ++s) {
            lo = std::min(lo, buf[size_t(s)]);
            hi = std::max(hi, buf[size_t(s)]);
            sum += buf[size_t(s)];
            ++cnt;
        }
    }
    *mn = lo; *mx = hi; *count = cnt;
    *mean = cnt > 0 ? float(sum / cnt) : 0.0f;
}

void testPyramidFinestLevel(bool ragged) {
    section(ragged ? "Pyramid: finest level matches brute force (ragged edges)"
                    : "Pyramid: finest level matches brute force (exact multiples)");
    int64_t traceCount = ragged ? 37 : 32;
    int samplesPerTrace = ragged ? 53 : 64;
    int blockFactor = 8;

    auto f = segy::test::makeSyntheticSegy(traceCount, samplesPerTrace, segy::kIbmFloat32,
                                            [](int64_t t, int s) { return std::sin(double(t) * 0.3) * 1000.0 + s; });

    segy::ThreadPool pool(4);
    segy::BuildParams bp;
    bp.fileBase = f.bytes.data();
    bp.fileSize = f.bytes.size();
    bp.traceCount = traceCount;
    bp.samplesPerTrace = samplesPerTrace;
    bp.formatCode = segy::kIbmFloat32;
    bp.traceStrideBytes = f.traceStrideBytes;
    bp.blockFactor = blockFactor;

    segy::Pyramid pyramid = segy::buildPyramid(bp, pool);
    CHECK(!pyramid.levels.empty());
    const segy::PyramidLevel& level0 = pyramid.levels.front();
    CHECK(level0.traceBlocks == int((traceCount + blockFactor - 1) / blockFactor));
    CHECK(level0.sampleBlocks == int((samplesPerTrace + blockFactor - 1) / blockFactor));

    for (int tb = 0; tb < level0.traceBlocks; ++tb) {
        for (int sb = 0; sb < level0.sampleBlocks; ++sb) {
            int64_t traceStart = int64_t(tb) * blockFactor;
            int64_t traceEnd = std::min<int64_t>(traceCount, traceStart + blockFactor);
            int sampleStart = sb * blockFactor;
            int sampleEnd = std::min(samplesPerTrace, sampleStart + blockFactor);
            float mn, mx, mean; int32_t cnt;
            bruteForceBlockStats(f, traceStart, traceEnd, sampleStart, sampleEnd, &mn, &mx, &mean, &cnt);
            size_t idx = level0.index(tb, sb);
            CHECK(level0.count[idx] == cnt);
            CHECK_NEAR(level0.minv[idx], mn, 1e-2);
            CHECK_NEAR(level0.maxv[idx], mx, 1e-2);
            CHECK_NEAR(level0.mean[idx], mean, 1e-2);
        }
    }
}

void testPyramidCoarseLevelsExact() {
    section("Pyramid: coarser levels' min/max/mean are exact vs. brute force over raw data");
    int64_t traceCount = 130; // not a power of the block factor -> exercises ragged coarsening too
    int samplesPerTrace = 70;
    int blockFactor = 4;

    auto f = segy::test::makeSyntheticSegy(traceCount, samplesPerTrace, segy::kIeeeFloat32,
                                            [](int64_t t, int s) { return double((t * 31 + s * 7) % 2001) - 1000.0; });

    segy::ThreadPool pool(4);
    segy::BuildParams bp;
    bp.fileBase = f.bytes.data();
    bp.fileSize = f.bytes.size();
    bp.traceCount = traceCount;
    bp.samplesPerTrace = samplesPerTrace;
    bp.formatCode = segy::kIeeeFloat32;
    bp.traceStrideBytes = f.traceStrideBytes;
    bp.blockFactor = blockFactor;

    segy::Pyramid pyramid = segy::buildPyramid(bp, pool);
    CHECK(pyramid.levels.size() >= 2);

    // Check level 1 (second-finest) directly against brute force over raw
    // trace/sample ranges -- this validates that coarsening composes
    // correctly (min-of-mins, max-of-maxes, exact weighted mean) and that
    // ragged edges at the coarser level are handled.
    const segy::PyramidLevel& level1 = pyramid.levels[1];
    int64_t rawTraceFactor = level1.traceFactor;
    int64_t rawSampleFactor = level1.sampleFactor;
    for (int tb = 0; tb < level1.traceBlocks; ++tb) {
        for (int sb = 0; sb < level1.sampleBlocks; ++sb) {
            int64_t traceStart = int64_t(tb) * rawTraceFactor;
            int64_t traceEnd = std::min<int64_t>(traceCount, traceStart + rawTraceFactor);
            int sampleStart = int(sb * rawSampleFactor);
            int sampleEnd = int(std::min<int64_t>(samplesPerTrace, sampleStart + rawSampleFactor));
            float mn, mx, mean; int32_t cnt;
            bruteForceBlockStats(f, traceStart, traceEnd, sampleStart, sampleEnd, &mn, &mx, &mean, &cnt);
            size_t idx = level1.index(tb, sb);
            CHECK(level1.count[idx] == cnt);
            CHECK_NEAR(level1.minv[idx], mn, 1e-3);
            CHECK_NEAR(level1.maxv[idx], mx, 1e-3);
            CHECK_NEAR(level1.mean[idx], mean, 1e-3);
        }
    }

    // Global min/max (from the coarsest level) must equal the true global
    // min/max of the whole file.
    float trueMin, trueMax, trueMean; int32_t trueCnt;
    bruteForceBlockStats(f, 0, traceCount, 0, samplesPerTrace, &trueMin, &trueMax, &trueMean, &trueCnt);
    CHECK_NEAR(pyramid.globalMin, trueMin, 1e-3);
    CHECK_NEAR(pyramid.globalMax, trueMax, 1e-3);
}

void testEmptyAndDegenerateInputs() {
    section("Degenerate inputs: zero traces / zero samples don't crash");
    segy::ThreadPool pool(2);
    segy::BuildParams bp;
    bp.traceCount = 0;
    bp.samplesPerTrace = 0;
    segy::Pyramid p = segy::buildPyramid(bp, pool);
    CHECK(p.levels.empty());
}

// ---------------------------------------------------------------------
// Header-based select/sort (segy_select.h): scanTraceHeaders/selectTraces/
// sortTraceIndices, plus the segy_pyramid.h traceIndexMap seam they feed
// into -- see native/README.md for the design rationale (why this is a
// pyramid-rebuild-over-an-index-list rather than a second copy of the
// file).

// Overwrites the CDP field (bytes 21-24) makeSyntheticSegy itself doesn't
// touch, with a distinct, easily-invertible value per trace -- lets tests
// pick an exact expected subset/order from the formula alone.
void setSyntheticCdp(segy::test::SyntheticFile& f, int64_t traceCount, const std::function<int32_t(int64_t)>& cdpFor) {
    for (int64_t t = 0; t < traceCount; ++t) {
        size_t off = segy::kHeaderTotalSize + size_t(t) * f.traceStrideBytes + 20; // CDP, bytes 21-24
        segy::test::writeI32BE(f.bytes, off, cdpFor(t));
    }
}

void testSelectScanTraceHeadersMatchesParseTraceHeader() {
    section("Select: scanTraceHeaders matches parseTraceHeader for every trace");
    int64_t traceCount = 53; // deliberately not a multiple of any thread count
    int samplesPerTrace = 10;
    auto f = segy::test::makeSyntheticSegy(traceCount, samplesPerTrace, segy::kIeeeFloat32,
                                            [](int64_t, int s) { return double(s); });
    setSyntheticCdp(f, traceCount, [](int64_t t) { return int32_t(1000 + t * 3); });

    segy::ThreadPool pool(4);
    segy::TraceHeaderColumns columns = segy::scanTraceHeaders(f.bytes.data(), traceCount, f.traceStrideBytes, pool);
    CHECK(columns.traceCount() == traceCount);

    for (int64_t t = 0; t < traceCount; ++t) {
        const uint8_t* headerBase = f.bytes.data() + segy::kHeaderTotalSize + size_t(t) * f.traceStrideBytes;
        segy::TraceHeader expected = segy::parseTraceHeader(headerBase);
        CHECK(columns.traceSequenceLine[size_t(t)] == expected.traceSequenceLine);
        CHECK(columns.traceNumber[size_t(t)] == expected.traceNumber);
        CHECK(columns.cdp[size_t(t)] == expected.cdp);
        CHECK(columns.cdp[size_t(t)] == 1000 + t * 3);
    }
}

void testSelectTracesFiltersByRangeAndIncrement() {
    section("Select: min/max/inc filtering, and AND across multiple criteria");
    int64_t traceCount = 40;
    int samplesPerTrace = 4;
    auto f = segy::test::makeSyntheticSegy(traceCount, samplesPerTrace, segy::kIeeeFloat32,
                                            [](int64_t, int) { return 0.0; });
    // cdp cycles 0,10,20,...,390; traceNumber (already written by
    // makeSyntheticSegy) is t+1 -- two independent, verifiable idents.
    setSyntheticCdp(f, traceCount, [](int64_t t) { return int32_t(t * 10); });

    segy::ThreadPool pool(4);
    segy::TraceHeaderColumns columns = segy::scanTraceHeaders(f.bytes.data(), traceCount, f.traceStrideBytes, pool);

    // Empty criteria: every trace, in file order.
    std::vector<int64_t> all = segy::selectTraces(columns, {});
    CHECK(all.size() == size_t(traceCount));
    for (int64_t t = 0; t < traceCount; ++t) CHECK(all[size_t(t)] == t);

    // cdp in [100, 300], stride 20 over cdp's own value domain (min=100) ->
    // cdp in {100,120,140,...,300} -> t in {10,12,14,...,30}.
    std::vector<segy::IdentCriterion> incCriteria = {{segy::IdentField::Cdp, 100, 300, 20}};
    std::vector<int64_t> incSelected = segy::selectTraces(columns, incCriteria);
    std::vector<int64_t> expectedInc;
    for (int64_t t = 10; t <= 30; t += 2) expectedInc.push_back(t);
    CHECK(incSelected == expectedInc);

    // Two criteria AND'd: cdp in [0,150] (t <= 15) AND traceNumber (t+1) in
    // [5,10] (t in [4,9]) -> t in [4,9].
    std::vector<segy::IdentCriterion> andCriteria = {
        {segy::IdentField::Cdp, 0, 150, 1},
        {segy::IdentField::TraceNumber, 5, 10, 1},
    };
    std::vector<int64_t> andSelected = segy::selectTraces(columns, andCriteria);
    std::vector<int64_t> expectedAnd = {4, 5, 6, 7, 8, 9};
    CHECK(andSelected == expectedAnd);
}

void testSortTraceIndicesMultiKeyStable() {
    section("Select: sortTraceIndices -- multi-key priority order, stable on ties");
    int64_t traceCount = 6;
    int samplesPerTrace = 2;
    auto f = segy::test::makeSyntheticSegy(traceCount, samplesPerTrace, segy::kIeeeFloat32,
                                            [](int64_t, int) { return 0.0; });
    // cdp: two traces share each value, so sorting by cdp alone leaves real
    // ties for traceNumber (t+1, already unique/ascending) to break.
    setSyntheticCdp(f, traceCount, [](int64_t t) { return int32_t(t / 2); }); // 0,0,1,1,2,2

    segy::ThreadPool pool(2);
    segy::TraceHeaderColumns columns = segy::scanTraceHeaders(f.bytes.data(), traceCount, f.traceStrideBytes, pool);

    // Start deliberately out of order so a no-op sort would be detectable.
    std::vector<int64_t> indices = {5, 3, 1, 4, 2, 0};
    segy::sortTraceIndices(indices, columns, {segy::IdentField::Cdp, segy::IdentField::TraceNumber});
    // cdp ascending (0,0,1,1,2,2), ties broken by traceNumber ascending ->
    // original file order, since that's exactly how cdp/traceNumber were
    // constructed here.
    std::vector<int64_t> expected = {0, 1, 2, 3, 4, 5};
    CHECK(indices == expected);

    // Empty sort key list is a documented no-op.
    std::vector<int64_t> untouched = {5, 3, 1, 4, 2, 0};
    segy::sortTraceIndices(untouched, columns, std::vector<segy::IdentField>{});

    // Per-key direction: CDP descending, then trace number ascending.
    std::vector<int64_t> mixed = {0, 1, 2, 3, 4, 5};
    segy::sortTraceIndices(mixed, columns,
                           std::vector<segy::SortKey>{{segy::IdentField::Cdp, true}, {segy::IdentField::TraceNumber, false}});
    bool mixedOrdered = true;
    for (size_t i = 1; i < mixed.size(); ++i) {
        const int32_t c0 = columns.cdp[size_t(mixed[i - 1])], c1 = columns.cdp[size_t(mixed[i])];
        const int32_t n0 = columns.traceNumber[size_t(mixed[i - 1])], n1 = columns.traceNumber[size_t(mixed[i])];
        mixedOrdered = mixedOrdered && (c0 > c1 || (c0 == c1 && n0 <= n1));
    }
    CHECK(mixedOrdered);
    CHECK(columns.offset.size() == columns.cdp.size());
    CHECK(untouched == std::vector<int64_t>({5, 3, 1, 4, 2, 0}));
}

void testPyramidTraceIndexMapMatchesDirectSubsetBuild() {
    section("Pyramid: traceIndexMap over a filtered/reordered subset matches building that subset directly");
    int64_t sourceTraceCount = 24;
    int samplesPerTrace = 16;
    int blockFactor = 4;
    auto formula = [](int64_t t, int s) { return std::sin(double(t) * 0.7 + double(s) * 0.05) * 750.0; };
    auto source = segy::test::makeSyntheticSegy(sourceTraceCount, samplesPerTrace, segy::kIbmFloat32, formula);

    // An arbitrary, non-contiguous, non-monotonic permutation/subset of the
    // source file's traces -- deliberately not "every trace in order" and
    // not "a contiguous range", to actually exercise the indirection.
    std::vector<int64_t> selected = {21, 3, 3, 17, 0, 9, 14};

    // The independently-built "expected" file: trace t's samples are
    // exactly source trace selected[t]'s samples, so a normal (no map)
    // pyramid build over THIS file is the ground truth for what
    // traceIndexMap is supposed to produce from `source` directly.
    auto expectedFile = segy::test::makeSyntheticSegy(
        int64_t(selected.size()), samplesPerTrace, segy::kIbmFloat32,
        [&](int64_t t, int s) { return formula(selected[size_t(t)], s); });

    segy::ThreadPool pool(4);

    segy::BuildParams mappedParams;
    mappedParams.fileBase = source.bytes.data();
    mappedParams.fileSize = source.bytes.size();
    mappedParams.traceCount = int64_t(selected.size());
    mappedParams.samplesPerTrace = samplesPerTrace;
    mappedParams.formatCode = segy::kIbmFloat32;
    mappedParams.traceStrideBytes = source.traceStrideBytes;
    mappedParams.blockFactor = blockFactor;
    mappedParams.traceIndexMap = selected.data();
    segy::Pyramid mappedPyramid = segy::buildPyramid(mappedParams, pool);

    segy::BuildParams directParams;
    directParams.fileBase = expectedFile.bytes.data();
    directParams.fileSize = expectedFile.bytes.size();
    directParams.traceCount = int64_t(selected.size());
    directParams.samplesPerTrace = samplesPerTrace;
    directParams.formatCode = segy::kIbmFloat32;
    directParams.traceStrideBytes = expectedFile.traceStrideBytes;
    directParams.blockFactor = blockFactor;
    segy::Pyramid directPyramid = segy::buildPyramid(directParams, pool);

    CHECK(mappedPyramid.levels.size() == directPyramid.levels.size());
    for (size_t lvl = 0; lvl < mappedPyramid.levels.size(); ++lvl) {
        const segy::PyramidLevel& a = mappedPyramid.levels[lvl];
        const segy::PyramidLevel& b = directPyramid.levels[lvl];
        CHECK(a.traceBlocks == b.traceBlocks);
        CHECK(a.sampleBlocks == b.sampleBlocks);
        for (size_t i = 0; i < a.minv.size(); ++i) {
            CHECK(a.count[i] == b.count[i]);
            CHECK_NEAR(a.minv[i], b.minv[i], 1e-3);
            CHECK_NEAR(a.maxv[i], b.maxv[i], 1e-3);
            CHECK_NEAR(a.mean[i], b.mean[i], 1e-3);
        }
    }
    CHECK_NEAR(mappedPyramid.globalMin, directPyramid.globalMin, 1e-3);
    CHECK_NEAR(mappedPyramid.globalMax, directPyramid.globalMax, 1e-3);

    // A null map (the default) must still behave exactly as before --
    // regression guard for the one added branch in the hot loop.
    segy::BuildParams identityParams = directParams;
    identityParams.fileBase = source.bytes.data();
    identityParams.fileSize = source.bytes.size();
    identityParams.traceCount = sourceTraceCount;
    identityParams.traceStrideBytes = source.traceStrideBytes;
    segy::Pyramid identityPyramid = segy::buildPyramid(identityParams, pool);
    CHECK(identityPyramid.traceCount == sourceTraceCount);
    CHECK(!identityPyramid.levels.empty());
}

// ---------------------------------------------------------------------
// Generic "nice" axis ticks (axis_ticks.h) -- the shared building block
// chrome.cpp's own Time-axis tests below exercise indirectly (and
// exhaustively: max line count, overlap avoidance, unit switching) through
// renderFrameWithChrome()'s full contract. This is a direct, minimal check
// of the function itself, now that it's also called straight from the
// Histogram/Spectrum plot widgets, not just from chrome.cpp.
void testAxisTicksBasicContract() {
    section("Axis ticks: max line count, value range, and pixel-position mapping");
    auto noOverlapCheck = [](const std::string&) { return 0; }; // widest label never overlaps
    std::vector<segy::AxisTick> ticks = segy::computeNiceAxisTicks(-42.0, 137.0, 800, 11, noOverlapCheck);
    CHECK(!ticks.empty());
    CHECK(ticks.size() <= 11);
    for (const segy::AxisTick& tk : ticks) {
        CHECK(tk.value >= -42.0 - 1e-6 && tk.value <= 137.0 + 1e-6);
        CHECK(tk.pixelPos >= 0 && tk.pixelPos <= 800);
    }
    // Consecutive ticks are evenly spaced (same "nice" interval throughout).
    for (size_t i = 2; i < ticks.size(); ++i) {
        double gapA = ticks[i - 1].value - ticks[i - 2].value;
        double gapB = ticks[i].value - ticks[i - 1].value;
        CHECK_NEAR(gapA, gapB, 1e-9);
    }

    // Degenerate inputs return empty rather than crashing.
    CHECK(segy::computeNiceAxisTicks(5.0, 5.0, 800, 11, nullptr).empty());  // zero range
    CHECK(segy::computeNiceAxisTicks(0.0, 100.0, 0, 11, nullptr).empty()); // zero pixel span
    CHECK(segy::computeNiceAxisTicks(0.0, 100.0, 800, 0, nullptr).empty()); // zero max lines

    // A measureWidth that always reports overlap forces maximal coarsening
    // down to a single-digit line count, not an infinite/unbounded interval.
    auto alwaysOverlap = [](const std::string&) { return 100000; };
    std::vector<segy::AxisTick> coarsened = segy::computeNiceAxisTicks(0.0, 100.0, 800, 11, alwaysOverlap);
    CHECK(coarsened.size() <= 2);
}

// ---------------------------------------------------------------------
// Color scales (colormap.h): the amplitude scale legend's right-click menu
// (viewer_qt.cpp) picks one of these by AppState::display.colorScale;
// renderer.cpp/chrome.cpp both go through applyColorScale() instead of
// calling a specific one directly.
void testColorScalesEndpointsAndZero() {
    section("Color scales: correct endpoint/zero colors for every scale, via the shared dispatcher");
    uint8_t r, g, b;

    // Red-White-Blue (the default/original): red at +1, white at 0, blue at -1.
    segy::applyColorScale(segy::ColorScale::RedWhiteBlue, 1.0f, &b, &g, &r);
    CHECK(r == 255 && g == 0 && b == 0);
    segy::applyColorScale(segy::ColorScale::RedWhiteBlue, 0.0f, &b, &g, &r);
    CHECK(r == 255 && g == 255 && b == 255);
    segy::applyColorScale(segy::ColorScale::RedWhiteBlue, -1.0f, &b, &g, &r);
    CHECK(r == 0 && g == 0 && b == 255);

    // Red-White-Black: same positive arm, black instead of blue negative.
    segy::applyColorScale(segy::ColorScale::RedWhiteBlack, 1.0f, &b, &g, &r);
    CHECK(r == 255 && g == 0 && b == 0);
    segy::applyColorScale(segy::ColorScale::RedWhiteBlack, 0.0f, &b, &g, &r);
    CHECK(r == 255 && g == 255 && b == 255);
    segy::applyColorScale(segy::ColorScale::RedWhiteBlack, -1.0f, &b, &g, &r);
    CHECK(r == 0 && g == 0 && b == 0);

    // Grayscale White->Black: linear across the whole range, not diverging
    // around a white zero -- midpoint is mid-gray, not white.
    segy::applyColorScale(segy::ColorScale::GrayscaleWhiteToBlack, -1.0f, &b, &g, &r);
    CHECK(r == 255 && g == 255 && b == 255);
    segy::applyColorScale(segy::ColorScale::GrayscaleWhiteToBlack, 1.0f, &b, &g, &r);
    CHECK(r == 0 && g == 0 && b == 0);
    segy::applyColorScale(segy::ColorScale::GrayscaleWhiteToBlack, 0.0f, &b, &g, &r);
    CHECK_NEAR(double(r), 127.5, 1.0);
    CHECK(r == g && g == b);

    // Grayscale Black->White: the exact reverse.
    segy::applyColorScale(segy::ColorScale::GrayscaleBlackToWhite, -1.0f, &b, &g, &r);
    CHECK(r == 0 && g == 0 && b == 0);
    segy::applyColorScale(segy::ColorScale::GrayscaleBlackToWhite, 1.0f, &b, &g, &r);
    CHECK(r == 255 && g == 255 && b == 255);

    // Yellow-Red-White-Black-Cyan: 5 stops, evenly spaced -- check all 5
    // exactly (t = -1, -0.5, 0, 0.5, 1).
    segy::applyColorScale(segy::ColorScale::YellowRedWhiteBlackCyan, -1.0f, &b, &g, &r);
    CHECK(r == 255 && g == 255 && b == 0); // yellow
    segy::applyColorScale(segy::ColorScale::YellowRedWhiteBlackCyan, -0.5f, &b, &g, &r);
    CHECK(r == 255 && g == 0 && b == 0); // red
    segy::applyColorScale(segy::ColorScale::YellowRedWhiteBlackCyan, 0.0f, &b, &g, &r);
    CHECK(r == 255 && g == 255 && b == 255); // white
    segy::applyColorScale(segy::ColorScale::YellowRedWhiteBlackCyan, 0.5f, &b, &g, &r);
    CHECK(r == 0 && g == 0 && b == 0); // black
    segy::applyColorScale(segy::ColorScale::YellowRedWhiteBlackCyan, 1.0f, &b, &g, &r);
    CHECK(r == 0 && g == 255 && b == 255); // cyan

    // Rainbow runs from violet through green to red.
    segy::applyColorScale(segy::ColorScale::Rainbow, -1.0f, &b, &g, &r);
    CHECK(r == 128 && g == 0 && b == 255);
    segy::applyColorScale(segy::ColorScale::Rainbow, 0.0f, &b, &g, &r);
    CHECK(r == 0 && g == 255 && b == 0);
    segy::applyColorScale(segy::ColorScale::Rainbow, 1.0f, &b, &g, &r);
    CHECK(r == 255 && g == 0 && b == 0);

    // Red-yellow-green can be flipped without changing the original palette.
    segy::applyColorScale(segy::ColorScale::RedYellowGreen, -1.0f, &b, &g, &r);
    CHECK(r == 255 && g == 0 && b == 0);
    segy::applyColorScale(segy::ColorScale::RedYellowGreen, 0.0f, &b, &g, &r);
    CHECK(r == 255 && g == 255 && b == 0);
    segy::applyColorScale(segy::ColorScale::RedYellowGreen, 1.0f, &b, &g, &r);
    CHECK(r == 0 && g == 255 && b == 0);
    segy::applyColorScale(segy::ColorScale::RedYellowGreen, -1.0f, &b, &g, &r, true);
    CHECK(r == 0 && g == 255 && b == 0);
    segy::applyColorScale(segy::ColorScale::RedYellowGreen, 1.0f, &b, &g, &r, true);
    CHECK(r == 255 && g == 0 && b == 0);

    // Out-of-range input clamps rather than extrapolating/undefined-behaving.
    segy::applyColorScale(segy::ColorScale::RedWhiteBlue, 5.0f, &b, &g, &r);
    CHECK(r == 255 && g == 0 && b == 0);
    segy::applyColorScale(segy::ColorScale::RedWhiteBlue, -5.0f, &b, &g, &r);
    CHECK(r == 0 && g == 0 && b == 255);
}

// ---------------------------------------------------------------------
// Chrome (time scale / color bar / grid lines): builds a small synthetic
// file+pyramid and exercises renderFrameWithChrome() through its public
// contract -- tick count, unit selection, overlap avoidance, and the
// color bar's polarity -- rather than reaching into its internal "nice
// interval" sequence generator directly. A crude but proportional
// measureWidth mock (7px/char) is enough to exercise the overlap-avoidance
// branch meaningfully without needing a real font.
segy::RenderContext makeChromeTestContext(segy::Pyramid& pyramidOut, int64_t traceCount, int samplesPerTrace,
                                           int16_t sampleIntervalUs, segy::ThreadPool& pool) {
    auto f = segy::test::makeSyntheticSegy(traceCount, samplesPerTrace, segy::kIeeeFloat32,
                                            [](int64_t t, int s) { return std::sin(double(t + s) * 0.05) * 1000.0; });
    segy::BuildParams bp;
    bp.fileBase = f.bytes.data();
    bp.fileSize = f.bytes.size();
    bp.traceCount = traceCount;
    bp.samplesPerTrace = samplesPerTrace;
    bp.formatCode = segy::kIeeeFloat32;
    bp.traceStrideBytes = f.traceStrideBytes;
    bp.blockFactor = 4;
    pyramidOut = segy::buildPyramid(bp, pool);

    segy::RenderContext ctx;
    ctx.file = nullptr; // forces the pyramid path regardless of visible-sample budget -- fine for testing chrome layout
    ctx.pyramid = &pyramidOut;
    ctx.binHeader.samplesPerTrace = int16_t(samplesPerTrace);
    ctx.binHeader.sampleIntervalUs = sampleIntervalUs;
    ctx.binHeader.formatCode = segy::kIeeeFloat32;
    ctx.traceCount = traceCount;
    ctx.traceStrideBytes = f.traceStrideBytes;
    ctx.pool = &pool;
    return ctx;
}

segy::TextMetrics crudeMetrics() {
    segy::TextMetrics m;
    m.fontHeightPx = 12;
    m.measureWidth = [](const std::string& s) { return int(s.size()) * 7; };
    return m;
}

void testChromeTickCountNeverExceedsMax() {
    section("Chrome: never more than 11 grid lines/ticks, across many view sizes");
    segy::ThreadPool pool(2);
    segy::Pyramid pyramid;
    segy::RenderContext ctx = makeChromeTestContext(pyramid, 500, 2000, 1000, pool); // 1000us -> 1ms/sample, 2000ms record
    segy::DisplaySettings settings;
    std::vector<uint32_t> canvas(400 * 600);

    for (int canvasHeight : {50, 100, 300, 600, 900}) {
        for (double sampleSpan : {50.0, 200.0, 500.0, 2000.0}) {
            segy::ViewRange view;
            view.traceStart = 0;
            view.traceEnd = 400;
            view.sampleStart = 0;
            view.sampleEnd = sampleSpan;
            canvas.assign(size_t(300) * size_t(canvasHeight), 0);
            segy::ChromeLayout chrome =
                segy::renderFrameWithChrome(ctx, view, settings, crudeMetrics(), canvas.data(), 300, canvasHeight);
            CHECK(chrome.ticks.size() <= 11);
        }
    }
}

void testChromeOverlapAvoidance() {
    section("Chrome: coarsens the interval rather than let rotated labels overlap");
    segy::ThreadPool pool(2);
    segy::Pyramid pyramid;
    segy::RenderContext ctx = makeChromeTestContext(pyramid, 500, 2000, 1000, pool);
    segy::DisplaySettings settings;
    segy::TextMetrics metrics = crudeMetrics();

    segy::ViewRange view;
    view.traceStart = 0;
    view.traceEnd = 400;
    view.sampleStart = 0;
    view.sampleEnd = 2000; // 2000ms visible

    // A very short canvas forces tight tick spacing -- the finest interval
    // that would satisfy "<=11 lines" alone would put labels closer
    // together than their own rendered width, so the algorithm must back
    // off to a coarser interval.
    int canvasHeight = 40;
    std::vector<uint32_t> canvas(size_t(300) * size_t(canvasHeight), 0);
    segy::ChromeLayout chrome =
        segy::renderFrameWithChrome(ctx, view, settings, metrics, canvas.data(), 300, canvasHeight);

    for (size_t i = 0; i + 1 < chrome.ticks.size(); ++i) {
        int gapPx = std::abs(chrome.ticks[i + 1].pixelY - chrome.ticks[i].pixelY);
        int neededPx = metrics.measureWidth(chrome.ticks[i].label) + 4;
        CHECK(gapPx >= neededPx);
    }
}

void testChromeTimeUnitSelection() {
    section("Chrome: time axis unit switches ms -> s for very long records, ms -> \xC2\xB5s for very short ones");
    segy::ThreadPool pool(2);
    segy::DisplaySettings settings;
    segy::TextMetrics metrics = crudeMetrics();
    std::vector<uint32_t> canvas(size_t(300) * 200, 0);
    segy::ViewRange view;
    view.traceStart = 0;
    view.traceEnd = 10;

    {
        // Both samplesPerTrace and sampleIntervalUs are int16_t in a real
        // SEG-Y binary header (max 32767 each), so this -- not an
        // arbitrarily large sample count -- is the realistic way to reach
        // a multi-digit-second record: 32767 samples * 32767us/sample ~=
        // 1,073,676 ms, just over the 1,000,000ms/7-digit threshold.
        segy::Pyramid pyramid;
        segy::RenderContext ctx = makeChromeTestContext(pyramid, 10, 32767, 32767, pool);
        view.sampleStart = 0;
        view.sampleEnd = 32767;
        auto chrome = segy::renderFrameWithChrome(ctx, view, settings, metrics, canvas.data(), 300, 200);
        CHECK(chrome.axisTitle == "Time (s)");
    }
    {  // 100 samples * 2us = 200us total record -- well under 1ms
        segy::Pyramid pyramid;
        segy::RenderContext ctx = makeChromeTestContext(pyramid, 10, 100, 2, pool);
        view.sampleStart = 0;
        view.sampleEnd = 100;
        auto chrome = segy::renderFrameWithChrome(ctx, view, settings, metrics, canvas.data(), 300, 200);
        CHECK(chrome.axisTitle == "Time (\xC2\xB5s)");
    }
    {  // 1000 samples * 1000us = 1,000,000us = 1000ms -- ordinary range, stays in ms
        segy::Pyramid pyramid;
        segy::RenderContext ctx = makeChromeTestContext(pyramid, 10, 1000, 1000, pool);
        view.sampleStart = 0;
        view.sampleEnd = 1000;
        auto chrome = segy::renderFrameWithChrome(ctx, view, settings, metrics, canvas.data(), 300, 200);
        CHECK(chrome.axisTitle == "Time (ms)");
    }
}

void testChromeColorBarPolarity() {
    section("Chrome: color bar is positive/red at the top, negative/blue at the bottom");
    segy::ThreadPool pool(2);
    segy::Pyramid pyramid;
    segy::RenderContext ctx = makeChromeTestContext(pyramid, 200, 500, 1000, pool);
    segy::DisplaySettings settings;
    segy::ViewRange view;
    view.traceStart = 0;
    view.traceEnd = 200;
    view.sampleStart = 0;
    view.sampleEnd = 500;

    int canvasWidth = 300, canvasHeight = 200;
    std::vector<uint32_t> canvas(size_t(canvasWidth) * size_t(canvasHeight), 0);
    segy::ChromeLayout chrome =
        segy::renderFrameWithChrome(ctx, view, settings, crudeMetrics(), canvas.data(), canvasWidth, canvasHeight);
    CHECK(chrome.colorBarWidth > 0);

    uint32_t topPixel = canvas[0];
    uint32_t bottomPixel = canvas[size_t(canvasHeight - 1) * size_t(canvasWidth)];
    int topR = int(uint8_t(topPixel >> 16)), topB = int(uint8_t(topPixel));
    int botR = int(uint8_t(bottomPixel >> 16)), botB = int(uint8_t(bottomPixel));
    CHECK(topR > topB);  // top of the color bar: positive amplitude -> red-dominant
    CHECK(botB > botR);  // bottom: negative amplitude -> blue-dominant
}

void testChromeSettingsToggleOffMargins() {
    section("Chrome: disabling color bar / time scale collapses their margins to zero width");
    segy::ThreadPool pool(2);
    segy::Pyramid pyramid;
    segy::RenderContext ctx = makeChromeTestContext(pyramid, 100, 300, 1000, pool);
    segy::ViewRange view;
    view.traceStart = 0;
    view.traceEnd = 100;
    view.sampleStart = 0;
    view.sampleEnd = 300;

    segy::DisplaySettings allOff;
    allOff.showColorBar = false;
    allOff.showTimeScale = false;
    allOff.showGridLines = false;
    std::vector<uint32_t> canvas(size_t(300) * 200, 0);
    segy::ChromeLayout chrome =
        segy::renderFrameWithChrome(ctx, view, allOff, crudeMetrics(), canvas.data(), 300, 200);
    CHECK(chrome.colorBarWidth == 0);
    CHECK(chrome.leftScaleWidth == 0);
    CHECK(chrome.rightScaleWidth == 0);
    CHECK(chrome.plotX == 0);
    CHECK(chrome.plotWidth == 300);
}

// ---------------------------------------------------------------------
// Wiggle display geometry (viewer/wiggle.cpp). Unlike the chrome tests
// above, computeWiggleLayout() always exact-decodes from a real mmap'd
// file (it never uses the pyramid for its own data), so this needs an
// actual MappedFile -- built by writing a synthetic file to a real temp
// file and opening it, rather than the ctx.file=nullptr shortcut the
// chrome tests use.
// Self-referential (ctx.file points at this same struct's file member), so
// it must always be constructed in place -- copying or moving it would
// leave ctx.file dangling (pointing at the old object's address, not the
// new one's). Deleted explicitly rather than left as an easy-to-hit trap.
struct WiggleTestFixture {
    segy::MappedFile file;
    segy::Pyramid pyramid;
    segy::RenderContext ctx;
    std::filesystem::path tempPath;

    WiggleTestFixture() = default;
    WiggleTestFixture(const WiggleTestFixture&) = delete;
    WiggleTestFixture(WiggleTestFixture&&) = delete;

    ~WiggleTestFixture() {
        file.close();
        std::error_code ec;
        std::filesystem::remove(tempPath, ec); // best-effort; Windows can't delete a still-mapped file
    }
};

void makeWiggleTestContext(WiggleTestFixture& fx, int64_t traceCount, int samplesPerTrace, segy::ThreadPool& pool,
                            const std::function<double(int64_t, int)>& sampleValue) {
    static int counter = 0;
    auto f = segy::test::makeSyntheticSegy(traceCount, samplesPerTrace, segy::kIeeeFloat32, sampleValue);

    fx.tempPath =
        std::filesystem::temp_directory_path() / ("segytest_wiggle_" + std::to_string(counter++) + ".sgy");
    FILE* out = std::fopen(fx.tempPath.string().c_str(), "wb");
    std::fwrite(f.bytes.data(), 1, f.bytes.size(), out);
    std::fclose(out);

    std::string err;
    fx.file.open(fx.tempPath, &err);

    segy::BuildParams bp;
    bp.fileBase = fx.file.data();
    bp.fileSize = fx.file.size();
    bp.traceCount = traceCount;
    bp.samplesPerTrace = samplesPerTrace;
    bp.formatCode = segy::kIeeeFloat32;
    bp.traceStrideBytes = f.traceStrideBytes;
    bp.blockFactor = 4;
    fx.pyramid = segy::buildPyramid(bp, pool);

    fx.ctx.file = &fx.file;
    fx.ctx.pyramid = &fx.pyramid;
    fx.ctx.binHeader.samplesPerTrace = int16_t(samplesPerTrace);
    fx.ctx.binHeader.sampleIntervalUs = 1000;
    fx.ctx.binHeader.formatCode = segy::kIeeeFloat32;
    fx.ctx.traceCount = traceCount;
    fx.ctx.traceStrideBytes = f.traceStrideBytes;
    fx.ctx.pool = &pool;
}

void testWiggleTraceCountBounded() {
    section("Wiggle: selected trace count never exceeds plotWidth/kMinPixelsPerTrace");
    segy::ThreadPool pool(2);
    WiggleTestFixture fx;
    makeWiggleTestContext(fx, 5000, 200, pool,
                           [](int64_t t, int s) { return std::sin(double(t + s) * 0.05) * 500.0; });
    segy::ViewRange view;
    view.traceStart = 0;
    view.traceEnd = 5000;
    view.sampleStart = 0;
    view.sampleEnd = 200;
    for (int plotWidth : {50, 137, 400, 1000}) {
        segy::WiggleLayout layout = segy::computeWiggleLayout(fx.ctx, view, plotWidth, 300);
        int maxAllowed = std::max(1, plotWidth / segy::kMinPixelsPerTrace);
        CHECK(int(layout.traces.size()) <= maxAllowed);
        CHECK(!layout.traces.empty());
    }
}

void testWiggleEnvelopePointCountBounded() {
    section("Wiggle: per-trace point count stays bounded even with a huge visible sample range");
    segy::ThreadPool pool(2);
    WiggleTestFixture fx;
    makeWiggleTestContext(fx, 50, 20000, pool,
                           [](int64_t t, int s) { return std::sin(double(s) * 0.01 + double(t)) * 500.0; });
    segy::ViewRange view;
    view.traceStart = 0;
    view.traceEnd = 50;
    view.sampleStart = 0;
    view.sampleEnd = 20000; // way more samples than plotHeight
    int plotHeight = 400;
    segy::WiggleLayout layout = segy::computeWiggleLayout(fx.ctx, view, 200, plotHeight);
    CHECK(!layout.traces.empty());
    for (const auto& tr : layout.traces) {
        CHECK(int(tr.linePoints.size()) <= plotHeight * 2 + 4); // envelope: 2 vertices/row, small slack
    }
}

void testWiggleNoEnvelopeGivesOnePointPerSample() {
    section("Wiggle: not-oversampled view gives exactly one vertex per raw sample");
    segy::ThreadPool pool(2);
    WiggleTestFixture fx;
    makeWiggleTestContext(fx, 20, 150, pool,
                           [](int64_t t, int s) { return std::sin(double(s) * 0.1 + double(t)) * 300.0; });
    segy::ViewRange view;
    view.traceStart = 0;
    view.traceEnd = 20;
    view.sampleStart = 0;
    view.sampleEnd = 150; // 150 samples visible, plotHeight=400 -> not oversampled
    segy::WiggleLayout layout = segy::computeWiggleLayout(fx.ctx, view, 100, 400);
    CHECK(!layout.traces.empty());
    for (const auto& tr : layout.traces) {
        CHECK(int(tr.linePoints.size()) == 150);
    }
}

void testWigglePointsWithinPlotBounds() {
    section("Wiggle: all emitted points stay within plot-local pixel bounds");
    segy::ThreadPool pool(2);
    WiggleTestFixture fx;
    makeWiggleTestContext(fx, 300, 400, pool,
                           [](int64_t t, int s) { return std::sin(double(t + s) * 0.03) * 1000.0; });
    segy::ViewRange view;
    view.traceStart = 0;
    view.traceEnd = 300;
    view.sampleStart = 0;
    view.sampleEnd = 400;
    int plotWidth = 250, plotHeight = 300;
    segy::WiggleLayout layout = segy::computeWiggleLayout(fx.ctx, view, plotWidth, plotHeight);
    CHECK(!layout.traces.empty());
    for (const auto& tr : layout.traces) {
        for (const auto& p : tr.linePoints) {
            CHECK(p.y >= -1.0f && p.y <= float(plotHeight) + 1.0f);
            // A wiggle trace is allowed to overlap its neighbors' lanes for
            // large excursions (same as any real wiggle plot); this is a
            // sanity bound against a runaway/garbage coordinate, not a
            // tight one.
            CHECK(std::fabs(p.x - tr.baselineX) < float(plotWidth));
        }
    }
}

void testWiggleEnvelopeMatchesBruteForceMinMax() {
    section("Wiggle: envelope reduction preserves true min/max per row vs. brute force");
    segy::ThreadPool pool(2);
    std::mt19937 rng(42);
    std::uniform_real_distribution<double> dist(-1000.0, 1000.0);
    std::vector<double> raw(3000);
    for (auto& v : raw) v = dist(rng);
    int64_t traceCount = 1;
    int samplesPerTrace = int(raw.size());
    WiggleTestFixture fx;
    makeWiggleTestContext(fx, traceCount, samplesPerTrace, pool, [&](int64_t, int s) { return raw[size_t(s)]; });
    segy::ViewRange view;
    view.traceStart = 0;
    view.traceEnd = double(traceCount);
    view.sampleStart = 0;
    view.sampleEnd = double(samplesPerTrace);
    int plotWidth = 60;
    int plotHeight = 100;
    segy::WiggleLayout layout = segy::computeWiggleLayout(fx.ctx, view, plotWidth, plotHeight);
    CHECK(layout.traces.size() == 1);
    const segy::WiggleTrace& tr = layout.traces.front();
    CHECK(int(tr.linePoints.size()) == plotHeight * 2);

    float clip = segy::autoClip(fx.pyramid);
    float halfLane = float(plotWidth) / 2.0f; // exactly 1 selected trace
    double sampleSpan = view.sampleEnd - view.sampleStart;
    for (int y = 0; y < plotHeight; ++y) {
        double rowStart = view.sampleStart + double(y) / plotHeight * sampleSpan;
        double rowEnd = view.sampleStart + double(y + 1) / plotHeight * sampleSpan;
        int rs0 = std::clamp(int(std::floor(rowStart)), 0, samplesPerTrace - 1);
        int rs1 = std::clamp(int(std::ceil(rowEnd)), rs0, samplesPerTrace - 1);
        double lo = raw[size_t(rs0)], hi = raw[size_t(rs0)];
        for (int s = rs0; s <= rs1; ++s) {
            lo = std::min(lo, raw[size_t(s)]);
            hi = std::max(hi, raw[size_t(s)]);
        }
        float expLo = tr.baselineX + float(lo / clip) * halfLane;
        float expHi = tr.baselineX + float(hi / clip) * halfLane;
        float gotA = tr.linePoints[size_t(y) * 2].x;
        float gotB = tr.linePoints[size_t(y) * 2 + 1].x;
        CHECK_NEAR(std::min(gotA, gotB), std::min(expLo, expHi), 0.01);
        CHECK_NEAR(std::max(gotA, gotB), std::max(expLo, expHi), 0.01);
    }
}

// ---------------------------------------------------------------------
// Amplitude histogram / spectrum (viewer/analysis.cpp), backing the
// toolbar's Histogram/Spectrum dialogs. Reuses WiggleTestFixture since it
// already builds a real mmap'd synthetic file + RenderContext, which
// computeHistogram()/computeSpectrum() need for the same reason
// computeWiggleLayout() does (both exact-decode, never use the pyramid).
void testHistogramBinsMatchKnownDistribution() {
    section("Analysis: histogram bins/cumulative match a known distribution exactly");
    segy::ThreadPool pool(2);
    int samplesPerTrace = 100;
    WiggleTestFixture fx;
    // Sample value == its own index (0..99) -- with range [0,100) split into
    // 10 bins, each bin should get exactly 10 of the 100 samples (10%).
    makeWiggleTestContext(fx, 1, samplesPerTrace, pool, [](int64_t, int s) { return double(s); });
    segy::HistogramResult result = segy::computeHistogram(fx.ctx, 0, 1, 0, samplesPerTrace, 10, 0.0f, 100.0f);
    CHECK(result.sampleCount == 100);
    CHECK(int(result.percentOfTotal.size()) == 10);
    for (float percent : result.percentOfTotal) CHECK_NEAR(percent, 10.0f, 0.01f);
    float expectedCumulative = 0.0f;
    for (float cumulative : result.cumulativePercent) {
        expectedCumulative += 10.0f;
        CHECK_NEAR(cumulative, expectedCumulative, 0.01f);
    }
    CHECK_NEAR(result.cumulativePercent.back(), 100.0f, 0.01f);
}

void testHistogramClampsOutOfRangeValues() {
    section("Analysis: histogram clamps out-of-range values into the edge bins (saturating, not dropped)");
    segy::ThreadPool pool(2);
    WiggleTestFixture fx;
    // All 50 samples are far above the [0,10) range under test -- every one
    // should land in the last bin rather than being silently discarded.
    makeWiggleTestContext(fx, 1, 50, pool, [](int64_t, int) { return 9999.0; });
    segy::HistogramResult result = segy::computeHistogram(fx.ctx, 0, 1, 0, 50, 5, 0.0f, 10.0f);
    CHECK(result.sampleCount == 50);
    for (size_t i = 0; i + 1 < result.percentOfTotal.size(); ++i) CHECK(result.percentOfTotal[i] == 0.0f);
    CHECK_NEAR(result.percentOfTotal.back(), 100.0f, 0.01f);
}

void testSpectrumPeaksAtKnownFrequency() {
    section("Analysis: spectrum peaks at a pure sine wave's own frequency");
    segy::ThreadPool pool(2);
    int samplesPerTrace = 256;
    double sampleIntervalUs = 1000.0; // 1 kHz sample rate
    double dt = sampleIntervalUs / 1'000'000.0;
    int targetBin = 30; // an exact FFT bin, so the peak isn't split by leakage
    double freqHz = double(targetBin) / (double(samplesPerTrace) * dt);
    WiggleTestFixture fx;
    makeWiggleTestContext(fx, 1, samplesPerTrace, pool, [&](int64_t, int s) {
        return 1000.0 * std::sin(2.0 * std::acos(-1.0) * freqHz * double(s) * dt);
    });
    segy::SpectrumResult result =
        segy::computeSpectrum(fx.ctx, 0, 1, 0, samplesPerTrace, sampleIntervalUs, /*smoothPoints=*/1);
    CHECK(!result.amplitudeDb.empty());
    size_t peakBin = 0;
    for (size_t i = 1; i < result.amplitudeDb.size(); ++i) {
        if (result.amplitudeDb[i] > result.amplitudeDb[peakBin]) peakBin = i;
    }
    // Hann windowing spreads a pure tone's energy across a couple of
    // adjacent bins, so the peak lands within +-1 bin of the true one, not
    // necessarily exactly on it.
    CHECK(std::abs(int(peakBin) - targetBin) <= 1);
    CHECK_NEAR(result.amplitudeDb[peakBin], 0.0f, 0.5f); // it's the reference peak, ~0 dB by construction
    CHECK(result.amplitudeDb[peakBin] - result.amplitudeDb[peakBin + 20] > 10.0f); // clearly a peak, not flat noise
    CHECK_NEAR(result.frequencyHz[targetBin], float(freqHz), 0.01f);
}

// ---------------------------------------------------------------------
// Edit > Processing > Bandpass's filter (viewer/iirfilter.cpp, Butterworth +
// sosfiltfilt) on a two-tone signal -- an end-to-end check alongside the
// scipy reference values above.
void testBandpassFilterIsolatesPassband() {
    section("Bandpass: isolates the passband, rejects a strong out-of-band component");
    int n = 512;
    double sampleIntervalUs = 1000.0; // 1 kHz sample rate
    double dt = sampleIntervalUs / 1'000'000.0;
    int passBin = 10; // ~19.53 Hz -- inside the passband below
    int stopBin = 80; // ~156.25 Hz -- well above highCut
    double freqPass = double(passBin) / (double(n) * dt);
    double freqStop = double(stopBin) / (double(n) * dt);

    std::vector<float> inputTrace(static_cast<size_t>(n));
    std::vector<float> expectedPassOnly(static_cast<size_t>(n));
    for (int s = 0; s < n; ++s) {
        double t = double(s) * dt;
        float passComponent = float(std::sin(2.0 * std::acos(-1.0) * freqPass * t));
        float stopComponent = float(std::sin(2.0 * std::acos(-1.0) * freqStop * t));
        inputTrace[size_t(s)] = passComponent + stopComponent;
        expectedPassOnly[size_t(s)] = passComponent;
    }

    const double fs = 1'000'000.0 / sampleIntervalUs;
    // A wide band around the 19.5 Hz tone (its gain there is ~1), far below
    // the 156 Hz tone.
    std::vector<segy::Biquad> sos = segy::designButterworthBand({8.0, 50.0, 4}, fs);
    std::vector<float> filtered = inputTrace;
    segy::sosFiltFilt(sos, filtered);

    CHECK(filtered.size() == inputTrace.size());
    // Zero phase: no shift, so in the middle of the trace the passband tone
    // comes back on top of the original. The ends are a different matter:
    // no filter knows the data past them, and with only 512 samples an
    // 8 Hz corner's ringing reaches well inside (scipy gives the same edge
    // error -- this is the filter, not the port; see native/README.md). So
    // the middle half is held to a tight bound and the whole trace only to
    // "no blow-up".
    float middleDiff = 0.0f, wholeDiff = 0.0f;
    for (int s = 0; s < n; ++s) {
        float d = std::abs(filtered[size_t(s)] - expectedPassOnly[size_t(s)]);
        wholeDiff = std::max(wholeDiff, d);
        if (s >= n / 4 && s < 3 * n / 4) middleDiff = std::max(middleDiff, d);
    }
    std::printf("   two-tone bandpass: max |filtered - pass-only| middle half %.3g, whole trace %.3g\n", middleDiff,
                wholeDiff);
    // Bounds sit just above what scipy itself gives for this exact case
    // (sosfiltfilt, padtype='even': middle 0.0492, whole 0.637).
    CHECK(middleDiff < 0.06f);
    CHECK(wholeDiff < 0.7f);

    // A passband well above both components should suppress the trace to
    // near-silence, not leave it mostly unfiltered. Again the middle is
    // what's well-defined (scipy: 0.0000 there, 0.233 at the ends).
    std::vector<float> silenced = inputTrace;
    segy::sosFiltFilt(segy::designButterworthBand({300.0, 450.0, 6}, fs), silenced);
    float middleAbs = 0.0f, wholeAbs = 0.0f;
    for (int s = 0; s < n; ++s) {
        float v = std::abs(silenced[size_t(s)]);
        wholeAbs = std::max(wholeAbs, v);
        if (s >= n / 4 && s < 3 * n / 4) middleAbs = std::max(middleAbs, v);
    }
    CHECK(middleAbs < 0.001f);
    CHECK(wholeAbs < 0.3f);
}

// ---------------------------------------------------------------------
// SEG-Y writer (src/segy_writer.cpp), backing Calculator/Bandpass/Save
// SEG-Y's generated-dataset output. Round-trips a small synthetic file
// through the app's own normal read path (MappedFile + parse* + decode*)
// rather than re-deriving the on-disk layout by hand a second time here.
void testGainCurveInterpolation() {
    section("Amplitude: computed gain interpolates in dB, holds ends, accepts unsorted pairs");
    std::vector<segy::GainPoint> curve = {{2000.0, 12.0}, {0.0, 0.0}, {1000.0, 6.0}}; // deliberately unsorted
    CHECK_NEAR(segy::gainCurveDbAt(curve, -50.0), 0.0, 1e-12);
    CHECK_NEAR(segy::gainCurveDbAt(curve, 0.0), 0.0, 1e-12);
    CHECK_NEAR(segy::gainCurveDbAt(curve, 500.0), 3.0, 1e-12);
    CHECK_NEAR(segy::gainCurveDbAt(curve, 1500.0), 9.0, 1e-12);
    CHECK_NEAR(segy::gainCurveDbAt(curve, 9999.0), 12.0, 1e-12);
    CHECK_NEAR(segy::gainCurveDbAt({}, 123.0), 0.0, 1e-12);

    // The per-frame table must agree with the single-point lookup at every
    // sample time, including a range starting mid-trace.
    segy::AmplitudeProcessing p;
    p.gainCurveEnabled = true;
    p.gainCurve = curve;
    const double dtMs = 4.0;
    const int first = 100, count = 600; // 400 ms .. 2796 ms: crosses both segments and the held end
    segy::AmplitudeProcessor proc(p, first, count, dtMs);
    CHECK(proc.active());
    std::vector<float> samples(size_t(count), 1.0f);
    proc.apply(samples.data());
    for (int i = 0; i < count; i += 37) {
        double expected = std::pow(10.0, segy::gainCurveDbAt(curve, double(first + i) * dtMs) / 20.0);
        CHECK_NEAR(samples[size_t(i)], expected, 1e-5 * expected);
    }
}

double windowRms(const std::vector<float>& v, int center, int half) {
    int lo = std::max(0, center - half), hi = std::min(int(v.size()) - 1, center + half);
    double sum = 0.0;
    for (int i = lo; i <= hi; ++i) sum += double(v[size_t(i)]) * v[size_t(i)];
    return std::sqrt(sum / double(hi - lo + 1));
}

void testAgcEqualizesAmplitude() {
    section("Amplitude: AGC brings a weak and a strong stretch to the same RMS, leaves dead traces at zero");
    const double dtMs = 2.0;
    const int n = 2000;
    std::vector<float> trace(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        double amp = i < n / 2 ? 0.01 : 100.0; // 80 dB jump halfway down
        trace[size_t(i)] = float(amp * std::sin(2.0 * 3.14159265358979 * 25.0 * i * dtMs / 1000.0));
    }
    segy::AmplitudeProcessing p;
    p.agcEnabled = true;
    p.agcWindowMs = 200.0;
    int half = segy::AmplitudeProcessor::paddingSamples(p, dtMs);
    CHECK(half == 50);
    segy::AmplitudeProcessor proc(p, 0, n, dtMs);
    proc.apply(trace.data());
    // Away from the jump and the trace ends, every window's RMS is ~1.
    for (int c : {200, 400, 1400, 1700}) CHECK_NEAR(windowRms(trace, c, half), 1.0, 0.05);

    std::vector<float> dead(500, 0.0f);
    segy::AmplitudeProcessor deadProc(p, 0, 500, dtMs);
    deadProc.apply(dead.data());
    bool allZero = std::all_of(dead.begin(), dead.end(), [](float v) { return v == 0.0f; });
    CHECK(allZero);
}

void testAgcIsViewIndependent() {
    section("Amplitude: AGC on a padded sub-range matches AGC on the whole trace (panning doesn't shift values)");
    const double dtMs = 4.0;
    const int n = 1500;
    std::mt19937 rng(7);
    std::normal_distribution<float> noise(0.0f, 1.0f);
    std::vector<float> full(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) full[size_t(i)] = noise(rng) * float(1.0 + i * 0.05); // growing amplitude
    std::vector<float> raw = full;

    segy::AmplitudeProcessing p;
    p.agcEnabled = true;
    p.agcWindowMs = 300.0;
    p.gainCurveEnabled = true;
    p.gainCurve = {{0.0, 0.0}, {6000.0, 20.0}};
    segy::AmplitudeProcessor(p, 0, n, dtMs).apply(full.data());

    // What renderer.cpp/wiggle.cpp do for a view showing samples [s0, s1).
    const int s0 = 600, s1 = 900;
    const int pad = segy::AmplitudeProcessor::paddingSamples(p, dtMs);
    const int ps0 = std::max(0, s0 - pad), ps1 = std::min(n, s1 + pad);
    std::vector<float> part(raw.begin() + ps0, raw.begin() + ps1);
    segy::AmplitudeProcessor(p, ps0, ps1 - ps0, dtMs).apply(part.data());
    for (int s = s0; s < s1; s += 7) {
        float a = full[size_t(s)], b = part[size_t(s - ps0)];
        CHECK_NEAR(b, a, 1e-4 * std::max(1.0f, std::fabs(a)));
    }
}

void testAgcClipReplacesRawAndManualClip() {
    section("Amplitude: with AGC on, the display clip is 100/level (gain on top), manual clip ignored");
    segy::AmplitudeProcessing p;
    CHECK_NEAR(segy::processedBaseClip(1234.0f, p), 1234.0, 1e-3); // AGC off: untouched
    p.agcEnabled = true;
    p.agcLevelPercent = 25.0;
    CHECK_NEAR(segy::processedBaseClip(1234.0f, p), 4.0, 1e-6);

    segy::ManualClip manual;
    manual.enabled = true;
    manual.posMagnitude = 50.0f;
    manual.negMagnitude = 70.0f;
    float pos = 0.0f, neg = 0.0f;
    segy::displayClipPosNeg(1234.0f, 6.0, manual, &p, &pos, &neg);
    double g = std::pow(10.0, 6.0 / 20.0);
    CHECK_NEAR(pos, 4.0 / g, 1e-5);
    CHECK_NEAR(neg, 4.0 / g, 1e-5);
    segy::displayClipPosNeg(1234.0f, 0.0, manual, nullptr, &pos, &neg); // no processing: manual clip wins
    CHECK_NEAR(pos, 50.0, 1e-5);
    CHECK_NEAR(neg, 70.0, 1e-5);
}

// Reference values from scipy 1.18.1:
//   sos = signal.butter(4, [lo, hi], btype='band', fs=250, output='sos')   (or btype='high')
//   y = signal.sosfiltfilt(sos, x)   # defaults: padtype='odd', default padlen
// for the x defined in testSosFiltFiltMatchesScipy, sampled at these indices
// (both trace ends included, since edge handling is the point of filtfilt).
struct ScipyFiltFiltCase {
    const char* kind;
    int order;
    double lo, hi;
    int sections;
    int padlen; // scipy's default padlen for these sections
    double expected[17];
};
const int kScipyIndices[17] = {0, 1, 2, 5, 13, 27, 60, 125, 250, 375, 440, 470, 486, 494, 497, 498, 499};
const ScipyFiltFiltCase kScipyCases[] = {
{"band", 4, 1, 2, 4, 27, {0.223853612, 0.25079602, 0.277742311, 0.358223342, 0.563344698, 0.83939747, 0.681321106, -1.13790195, 0.118475304, 0.272789323, -0.0582243464, -0.0238738653, -0.00665632873, -0.00256012338, -0.00165162308, -0.00140998938, -0.0011956568}},
{"band", 4, 8, 16, 4, 27, {-0.00363811356, 0.142572771, 0.274892792, 0.468906538, -0.3908038, 0.393420316, -0.228708124, 0.146747123, 0.147859751, 0.149945831, 0.433211376, -0.316598708, 0.306313543, -0.239707554, -0.152498661, -0.101800991, -0.0498335606}},
{"band", 4, 32, 64, 4, 27, {-0.000530618592, 0.290142002, 0.180675348, -0.00236031703, -0.176995792, 0.176181038, -1.51855983e-05, 8.91103116e-07, 8.90360125e-07, 9.28771652e-07, -5.34064135e-05, 0.000146975442, 0.275856213, -0.322850113, 0.193522307, 0.090948682, 0.00224788324}},
{"high", 4, 64, 0, 2, 15, {-0.000137877059, 0.170126863, -0.186690923, -0.189460771, -0.189951842, -0.18624516, -0.117176204, 3.10563479e-08, 3.10563589e-08, 3.10563711e-08, 0.11717625, 0.189594116, -0.0347458244, -0.199685509, -0.113783845, 0.102983317, 0.000112874669}},
// Lowpass, and odd orders (a first-order section, which changes scipy's padlen):
{"low", 4, 30, 0, 2, 15, {0.847754508, 1.01796082, 1.1673849, 1.38581197, 0.75496796, 2.02189264, 1.37134229, 0.0976905965, 1.3476906, 2.5976906, 1.24398134, 0.422144885, 1.53007597, 1.01831364, 1.27442346, 1.26740922, 1.21756888}},
{"band", 3, 10, 50, 3, 21, {0.00862475078, 0.295811509, 0.365163299, 0.420058315, -0.438414846, 0.435291751, -0.185182261, 0.124940497, 0.124944732, 0.124948555, 0.367775998, -0.252060972, 0.390362596, -0.453563758, 0.258124144, 0.200595474, -0.0453726968}},
{"high", 5, 20, 0, 3, 18, {0.00764032967, 0.459284692, 0.00127990247, -0.189115319, -0.356170043, -0.0174173143, -0.118710361, 0.000774583256, 0.000774583483, 0.000774581868, 0.119808336, 0.188979343, 0.264620754, -0.520561198, 0.24573382, 0.3195586, 0.00569829046}},
{"low", 1, 5, 0, 1, 6, {0.699277213, 0.760554959, 0.814355361, 0.940999982, 1.08760375, 1.59612174, 1.49482799, 0.0540116337, 1.22162426, 2.3892368, 0.936425068, 0.752563243, 1.17723602, 1.17067784, 1.20533731, 1.21287556, 1.21751893}},
};

void testSosFiltFiltMatchesScipy() {
    section("IIR: Butterworth sos + sosfiltfilt (odd padding, steady-state zi) matches scipy, edges included");
    const double fs = 250.0;
    const int n = 500;
    std::vector<float> x(static_cast<size_t>(n));
    const double twoPi = 2.0 * 3.14159265358979323846;
    for (int i = 0; i < n; ++i) {
        double t = i / fs;
        x[size_t(i)] = float(std::sin(twoPi * 1.5 * t) + 0.5 * std::sin(twoPi * 12.0 * t + 0.3) +
                             0.3 * std::sin(twoPi * 50.0 * t) + 0.2 * std::sin(twoPi * 90.0 * t) + 0.002 * i + 0.7);
    }
    for (const ScipyFiltFiltCase& c : kScipyCases) {
        const std::string kind = c.kind;
        std::vector<segy::Biquad> sos = kind == "band"   ? segy::butterworthBandpass(c.order, c.lo, c.hi, fs)
                                        : kind == "high" ? segy::butterworthHighpass(c.order, c.lo, fs)
                                                         : segy::butterworthLowpass(c.order, c.lo, fs);
        CHECK(int(sos.size()) == c.sections);
        CHECK(segy::sosFiltFiltDefaultPadlen(sos) == c.padlen);
        std::vector<float> y = x;
        segy::sosFiltFilt(sos, y, -1, segy::EdgePadding::Odd); // these references use scipy's default padtype
        double maxError = 0.0;
        for (int k = 0; k < 17; ++k) {
            double expected = c.expected[k];
            maxError = std::max(maxError, std::fabs(double(y[size_t(kScipyIndices[k])]) - expected));
            // float in/out vs. scipy's float64 throughout: allow float
            // rounding of the input (~1e-7 relative) carried through.
            CHECK_NEAR(y[size_t(kScipyIndices[k])], expected, 2e-6 + 2e-6 * std::fabs(expected));
        }
        std::printf("   %s order %d, %g-%g Hz: max |C++ - scipy| = %.2g\n", c.kind, c.order, c.lo, c.hi, maxError);
    }
}

// scipy.signal.sosfiltfilt(sos, x, padtype='even' | 'constant'), same x and
// sample indices as kScipyCases. The app's default is 'even'.
struct ScipyPaddingCase {
    const char* padtype;
    const char* kind;
    int order;
    double lo, hi;
    double expected[17];
};
const ScipyPaddingCase kScipyPaddingCases[] = {
{"even", "band", 4, 8, 16, {0.17168511, 0.163488014, 0.156648829, 0.119187789, -0.368137139, 0.466666941, -0.209508182, 0.146054539, 0.147745333, 0.15025987, 0.441604862, -0.307201322, 0.207835836, -0.186947024, -0.0424820905, 0.00666597049, 0.0465647368}},
{"even", "low", 4, 30, 0, {1.15931116, 1.17111032, 1.20519206, 1.35348924, 0.750848358, 2.02197831, 1.37134229, 0.0976905965, 1.3476906, 2.5976906, 1.24398133, 0.422145795, 1.52493605, 0.969900072, 1.33732166, 1.4341809, 1.46948833}},
{"even", "high", 5, 20, 0, {-0.363989644, 0.244909007, -0.0850445622, -0.113780089, -0.377197824, -0.0191061797, -0.118701908, 0.000774583862, 0.000774583483, 0.000774582763, 0.119825933, 0.186659539, 0.251239027, -0.544010937, 0.072042578, 0.132270173, -0.155704388}},
{"constant", "band", 4, 8, 16, {0.0840234983, 0.153030393, 0.215770811, 0.294047164, -0.37947047, 0.430043628, -0.219108153, 0.146400831, 0.147802542, 0.15010285, 0.437408119, -0.311900015, 0.25707469, -0.213327289, -0.0974903758, -0.0475675103, -0.00163441191}},
{"constant", "low", 4, 30, 0, {1.00353283, 1.09453557, 1.18628848, 1.36965061, 0.752908159, 2.02193547, 1.37134229, 0.0976905965, 1.3476906, 2.5976906, 1.24398133, 0.42214534, 1.52750601, 0.994106858, 1.30587256, 1.35079506, 1.34352861}},
{"constant", "high", 5, 20, 0, {-0.178174657, 0.352096849, -0.0418823298, -0.151447704, -0.366683933, -0.018261747, -0.118706135, 0.000774583559, 0.000774583483, 0.000774582315, 0.119817134, 0.187819441, 0.257929891, -0.532286067, 0.158888199, 0.225914387, -0.0750030487}},
};

void testSosFiltFiltPaddingTypesMatchScipy() {
    section("IIR: sosfiltfilt with even (the app's default) and constant padding matches scipy");
    const double fs = 250.0;
    const int n = 500;
    std::vector<float> x(static_cast<size_t>(n));
    const double twoPi = 2.0 * 3.14159265358979323846;
    for (int i = 0; i < n; ++i) {
        double t = i / fs;
        x[size_t(i)] = float(std::sin(twoPi * 1.5 * t) + 0.5 * std::sin(twoPi * 12.0 * t + 0.3) +
                             0.3 * std::sin(twoPi * 50.0 * t) + 0.2 * std::sin(twoPi * 90.0 * t) + 0.002 * i + 0.7);
    }
    for (const ScipyPaddingCase& c : kScipyPaddingCases) {
        const std::string kind = c.kind;
        std::vector<segy::Biquad> sos = kind == "band"   ? segy::butterworthBandpass(c.order, c.lo, c.hi, fs)
                                        : kind == "high" ? segy::butterworthHighpass(c.order, c.lo, fs)
                                                         : segy::butterworthLowpass(c.order, c.lo, fs);
        const bool even = std::string(c.padtype) == "even";
        std::vector<float> y = x;
        if (even) {
            segy::sosFiltFilt(sos, y); // default padding must be even
        } else {
            segy::sosFiltFilt(sos, y, -1, segy::EdgePadding::Constant);
        }
        double maxError = 0.0;
        for (int k = 0; k < 17; ++k) {
            double expected = c.expected[k];
            maxError = std::max(maxError, std::fabs(double(y[size_t(kScipyIndices[k])]) - expected));
            CHECK_NEAR(y[size_t(kScipyIndices[k])], expected, 2e-6 + 2e-6 * std::fabs(expected));
        }
        std::printf("   %s padding, %s order %d: max |C++ - scipy| = %.2g\n", c.padtype, c.kind, c.order, maxError);
    }
}

void testDesignButterworthBand() {
    section("IIR: Bandpass dialog's filter design -- band/lowpass/highpass selection and refusals");
    const double fs = 250.0; // Nyquist 125
    std::string error;
    CHECK(segy::designButterworthBand({10.0, 50.0, 4}, fs, &error).size() == 4);   // bandpass
    CHECK(segy::designButterworthBand({0.0, 50.0, 4}, fs, &error).size() == 2);    // no low cut -> lowpass
    CHECK(segy::designButterworthBand({10.0, 125.0, 4}, fs, &error).size() == 2);  // high at Nyquist -> highpass
    CHECK(segy::designButterworthBand({10.0, 300.0, 3}, fs, &error).size() == 2);  // odd-order highpass: 1 biquad + 1 first-order
    error.clear();
    CHECK(segy::designButterworthBand({0.0, 200.0, 4}, fs, &error).empty());       // both corners open
    CHECK(!error.empty());
    error.clear();
    CHECK(segy::designButterworthBand({60.0, 40.0, 4}, fs, &error).empty());       // low >= high
    CHECK(!error.empty());
    error.clear();
    CHECK(segy::designButterworthBand({130.0, 200.0, 4}, fs, &error).empty());     // low above Nyquist
    CHECK(!error.empty());
}

void testButterworthCornerGain() {
    section("IIR: Butterworth corners at -3 dB (|H| = 1/sqrt 2), unity in the passband");
    const double fs = 500.0;
    std::vector<segy::Biquad> sos = segy::butterworthBandpass(4, 10.0, 40.0, fs);
    auto gainAt = [&](double hz) {
        std::complex<double> z = std::exp(std::complex<double>(0.0, -2.0 * 3.14159265358979323846 * hz / fs));
        std::complex<double> h(1.0, 0.0);
        for (const segy::Biquad& q : sos) {
            h *= (q.b0 + q.b1 * z + q.b2 * z * z) / (1.0 + q.a1 * z + q.a2 * z * z);
        }
        return std::abs(h);
    };
    CHECK_NEAR(gainAt(10.0), 1.0 / std::sqrt(2.0), 1e-9);
    CHECK_NEAR(gainAt(40.0), 1.0 / std::sqrt(2.0), 1e-9);
    CHECK_NEAR(gainAt(20.0), 1.0, 1e-3);
    CHECK(gainAt(1.0) < 1e-3);
    CHECK(gainAt(200.0) < 1e-3);
}

// Synthetic section for the SIGCOR tests: Ricker reflections (peak `fPeak`
// Hz) at random times, dipping `dipSamples` per trace, plus independent
// white noise of standard deviation `noiseSigma` on every trace.
struct SigcorSynthetic {
    int traces = 0;
    int samples = 0;
    std::vector<std::vector<float>> data;
};

SigcorSynthetic makeSigcorSynthetic(int traces, int samples, double dtSeconds, double fPeak, double dipSamples,
                                    double signalScale, double noiseSigma, uint32_t seed) {
    SigcorSynthetic syn;
    syn.traces = traces;
    syn.samples = samples;
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> uniform(0.0, 1.0);
    std::normal_distribution<double> gauss(0.0, 1.0);
    struct Spike { double timeSamples, amplitude; };
    std::vector<Spike> spikes;
    for (int k = 0; k < samples / 3; ++k) spikes.push_back({uniform(rng) * (samples + 200) - 100, gauss(rng)});
    const double pi = 3.14159265358979323846;
    syn.data.assign(size_t(traces), std::vector<float>(size_t(samples), 0.0f));
    for (int tr = 0; tr < traces; ++tr) {
        for (const Spike& s : spikes) {
            double centre = s.timeSamples + dipSamples * tr;
            int lo = std::max(0, int(centre) - 40), hi = std::min(samples - 1, int(centre) + 40);
            for (int i = lo; i <= hi; ++i) {
                double t = (i - centre) * dtSeconds;
                double arg = pi * fPeak * t;
                syn.data[size_t(tr)][size_t(i)] += float(signalScale * s.amplitude * (1.0 - 2.0 * arg * arg) * std::exp(-arg * arg));
            }
        }
        for (int i = 0; i < samples; ++i) syn.data[size_t(tr)][size_t(i)] += float(noiseSigma * gauss(rng));
    }
    return syn;
}

void testSigcorHelpers() {
    section("Signal/Noise: cosine-squared window, Kaiser window, IRANSK draws");
    std::vector<float> w = segy::cosineSquaredWindow(100, 5.0);
    CHECK(w.size() == 100);
    CHECK_NEAR(w[49], 1.0, 1e-6);
    CHECK_NEAR(w[50], 1.0, 1e-6);
    CHECK(w[0] < 0.01f);
    CHECK(w[0] > 0.0f);
    bool symmetric = true;
    for (int i = 0; i < 100; ++i) symmetric = symmetric && std::fabs(w[size_t(i)] - w[size_t(99 - i)]) < 1e-6f;
    CHECK(symmetric);
    std::vector<float> flat = segy::cosineSquaredWindow(10, 100.0);
    CHECK(std::all_of(flat.begin(), flat.end(), [](float v) { return v == 1.0f; }));

    // Kaiser, beta 5: ends 1 / I0(5) = 1 / 27.239871823604442, centre 1.
    std::vector<double> k = segy::kaiserWindow(101, 5.0);
    CHECK(k.size() == 101);
    CHECK_NEAR(k[0], 1.0 / 27.239871823604442, 1e-12);
    CHECK_NEAR(k[100], k[0], 1e-15);
    CHECK_NEAR(k[50], 1.0, 1e-15);
    bool kaiserSymmetric = true;
    for (int i = 0; i < 101; ++i) kaiserSymmetric = kaiserSymmetric && std::fabs(k[size_t(i)] - k[size_t(100 - i)]) < 1e-15;
    CHECK(kaiserSymmetric);
    CHECK(segy::kaiserWindow(1, 5.0) == std::vector<double>{1.0});
    std::vector<double> rect = segy::kaiserWindow(8, 0.0);
    CHECK(std::all_of(rect.begin(), rect.end(), [](double v) { return v == 1.0; }));

    // NSKIP 3, IRANSK 2: skips 1..5, uniform and symmetric about 3; seeded.
    std::vector<int> draws = segy::sigcorSkipDraws(20001, 3, 2, 12345);
    CHECK(draws.size() == 20000);
    int hist[7] = {0, 0, 0, 0, 0, 0, 0};
    bool inRange = true;
    for (int s : draws) {
        inRange = inRange && s >= 1 && s <= 5;
        if (s >= 0 && s <= 6) ++hist[s];
    }
    CHECK(inRange);
    for (int s = 1; s <= 5; ++s) CHECK(hist[s] > 3700 && hist[s] < 4300);
    CHECK(segy::sigcorSkipDraws(20001, 3, 2, 12345) == draws);
    CHECK(segy::sigcorSkipDraws(20001, 3, 2, 7) != draws);
    std::vector<int> fixed = segy::sigcorSkipDraws(10, 4, 0, 12345);
    CHECK(fixed.size() == 9 && std::all_of(fixed.begin(), fixed.end(), [](int s) { return s == 4; }));
    CHECK(segy::sigcorSkipDraws(1, 3, 2, 1).empty());
}

// A line-by-line transliteration of the MATLAB reference
// sigcor_spectr_stndrd.m (SPECTR, NIPol = 1), with a plain O(N^2) DFT, to
// check computeSigcor against. The IRANSK draws come from
// segy::sigcorSkipDraws (checked on their own above).
struct SigcorReference {
    std::vector<double> trace, signal, noise;
    std::vector<segy::SigcorPair> pairs;
    int accepted = 0;
};

SigcorReference sigcorReference(const std::vector<std::vector<float>>& traces, int gate0, int gate1 /*inclusive*/,
                                double dt, const segy::SigcorParams& p) {
    SigcorReference ref;
    const int nTraces = int(traces.size());
    const int nGate = gate1 - gate0 + 1;
    const int shMax = int(std::lround(p.shmaxMs / 1000.0 / dt));
    int nfft = 1;
    while (nfft < nGate) nfft *= 2;
    const int nFreq = nfft / 2 + 1;
    const double pi = 3.14159265358979323846;
    std::vector<double> taper(static_cast<size_t>(nGate));
    auto i0 = [](double x) {
        double sum = 1.0, term = 1.0;
        for (int m = 1; m < 200; ++m) {
            term *= (x * x / 4.0) / (double(m) * m);
            sum += term;
        }
        return sum;
    };
    for (int t = 0; t < nGate; ++t) {
        double q = nGate == 1 ? 0.0 : 2.0 * t / (nGate - 1) - 1.0;
        taper[size_t(t)] = i0(p.kaiserBeta * std::sqrt(std::max(0.0, 1.0 - q * q))) / i0(p.kaiserBeta);
    }
    ref.trace.assign(size_t(nFreq), 0.0);
    ref.signal.assign(size_t(nFreq), 0.0);
    ref.noise.assign(size_t(nFreq), 0.0);
    auto overlap = [](const std::vector<double>& x, const std::vector<double>& y, int lag, std::vector<double>& xo,
                      std::vector<double>& yo) {
        const int n = int(x.size());
        xo.clear();
        yo.clear();
        if (lag >= 0) {
            for (int t = 0; t < n - lag; ++t) xo.push_back(x[size_t(t)]), yo.push_back(y[size_t(t + lag)]);
        } else {
            for (int t = -lag; t < n; ++t) xo.push_back(x[size_t(t)]);
            for (int t = 0; t < n + lag; ++t) yo.push_back(y[size_t(t)]);
        }
    };
    const std::vector<int> draws = segy::sigcorSkipDraws(nTraces, p.nskip, p.iransk, p.seed);
    for (int current = 1; current < nTraces; ++current) {
        const int skip = draws[size_t(current - 1)];
        const int earlier = current - (skip + 1);
        if (earlier < 0) continue;
        segy::SigcorPair pair;
        pair.earlierTrace = earlier;
        pair.currentTrace = current;
        pair.actualSkip = skip;
        std::vector<double> xRaw(static_cast<size_t>(nGate)), yRaw(static_cast<size_t>(nGate)), xo, yo;
        for (int t = 0; t < nGate; ++t) {
            xRaw[size_t(t)] = traces[size_t(earlier)][size_t(gate0 + t)];
            yRaw[size_t(t)] = traces[size_t(current)][size_t(gate0 + t)];
        }
        // findCorrelationPeak
        std::vector<double> c(size_t(2 * shMax + 1), std::nan(""));
        for (int lag = -shMax; lag <= shMax; ++lag) {
            overlap(xRaw, yRaw, lag, xo, yo);
            double sxy = 0, sxx = 0, syy = 0;
            for (size_t t = 0; t < xo.size(); ++t) sxy += xo[t] * yo[t], sxx += xo[t] * xo[t], syy += yo[t] * yo[t];
            double denom = std::sqrt(sxx * syy);
            if (denom > 0) c[size_t(lag + shMax)] = sxy / denom;
        }
        int idx = -1;
        for (int i = 0; i < int(c.size()); ++i) {
            if (!std::isnan(c[size_t(i)]) && (idx < 0 || c[size_t(i)] > c[size_t(idx)])) idx = i;
        }
        if (idx < 0) {
            pair.status = segy::SigcorPairStatus::Dead;
            ref.pairs.push_back(pair);
            continue;
        }
        pair.discreteLag = idx - shMax;
        pair.correlation = c[size_t(idx)];
        pair.parabolicLag = pair.discreteLag;
        const bool isEdge = idx == 0 || idx == int(c.size()) - 1;
        if (!isEdge) {
            double cm = c[size_t(idx - 1)], c0 = c[size_t(idx)], cp = c[size_t(idx + 1)];
            double denom = cm - 2 * c0 + cp;
            double m = std::max(1.0, std::fabs(c0));
            if (std::isfinite(denom) && std::fabs(denom) > std::nextafter(m, 2.0 * m) - m) {
                double delta = 0.5 * (cm - cp) / denom;
                if (std::fabs(delta) <= 1) pair.parabolicLag = pair.discreteLag + delta;
            }
        }
        if (isEdge) {
            pair.status = segy::SigcorPairStatus::AtShiftLimit;
            ref.pairs.push_back(pair);
            continue;
        }
        if (pair.correlation < p.ccmin) {
            pair.status = segy::SigcorPairStatus::LowCorrelation;
            ref.pairs.push_back(pair);
            continue;
        }
        const int lagApplied = int(std::round(pair.parabolicLag));
        pair.appliedLag = lagApplied;
        overlap(xRaw, yRaw, lagApplied, xo, yo);
        auto prepare = [&](std::vector<double>& v) {
            if (p.removeDc) {
                double mean = 0;
                for (double s : v) mean += s;
                mean /= double(v.size());
                for (double& s : v) s -= mean;
            }
            if (p.normalise) {
                double ms = 0;
                for (double s : v) ms += s * s;
                double r = std::sqrt(ms / double(v.size()));
                for (double& s : v) s = r > 0 ? s / r : 0.0;
            }
        };
        prepare(xo);
        prepare(yo);
        std::vector<double> xFull(size_t(nGate), 0.0), yFull(size_t(nGate), 0.0);
        const int first = lagApplied >= 0 ? 0 : -lagApplied;
        for (size_t t = 0; t < xo.size(); ++t) {
            xFull[first + t] = xo[t] * taper[first + t];
            yFull[first + t] = yo[t] * taper[first + t];
        }
        for (int f = 0; f < nFreq; ++f) {
            std::complex<double> X(0, 0), Y(0, 0);
            for (int t = 0; t < nGate; ++t) {
                std::complex<double> e = std::polar(1.0, -2.0 * pi * double(f) * double(t) / double(nfft));
                X += xFull[size_t(t)] * e;
                Y += yFull[size_t(t)] * e;
            }
            ref.trace[size_t(f)] += 0.5 * (std::norm(X) + std::norm(Y));
            ref.signal[size_t(f)] += (X * std::conj(Y)).real();
            ref.noise[size_t(f)] += 0.5 * std::norm(X - Y);
        }
        pair.status = segy::SigcorPairStatus::Accepted;
        ref.pairs.push_back(pair);
        ++ref.accepted;
    }
    for (int f = 0; f < nFreq && ref.accepted > 0; ++f) {
        ref.trace[size_t(f)] /= ref.accepted;
        ref.signal[size_t(f)] /= ref.accepted;
        ref.noise[size_t(f)] /= ref.accepted;
    }
    return ref;
}

void testSigcorAgainstReference() {
    section("Signal/Noise: computeSigcor == the MATLAB reference sigcor_spectr_stndrd (transliterated)");
    const double dt = 0.002;
    const int traces = 48, samples = 400;
    auto check = [&](const SigcorSynthetic& syn, const segy::SigcorParams& p, int gate0, int gate1,
                     const char* what) -> SigcorReference {
        segy::SigcorResult r = segy::computeSigcor(
            [&syn](int64_t idx, float* out) { std::copy(syn.data[size_t(idx)].begin(), syn.data[size_t(idx)].end(), out); },
            samples, 0, traces, gate0, gate1 + 1, dt * 1e6, p);
        SigcorReference ref = sigcorReference(syn.data, gate0, gate1, dt, p);
        CHECK(r.error.empty());
        CHECK(r.pairs.size() == ref.pairs.size());
        CHECK(r.pairsUsed == ref.accepted);
        bool samePairs = r.pairs.size() == ref.pairs.size();
        for (size_t i = 0; samePairs && i < r.pairs.size(); ++i) {
            const segy::SigcorPair &a = r.pairs[i], &b = ref.pairs[i];
            samePairs = a.earlierTrace == b.earlierTrace && a.currentTrace == b.currentTrace &&
                        a.actualSkip == b.actualSkip && a.status == b.status && a.discreteLag == b.discreteLag &&
                        a.appliedLag == b.appliedLag && std::fabs(a.parabolicLag - b.parabolicLag) < 1e-9 &&
                        (std::isnan(b.correlation) || std::fabs(a.correlation - b.correlation) < 1e-12);
        }
        CHECK(samePairs);
        if (ref.accepted == 0 || r.tracePower.size() != ref.trace.size()) {
            CHECK(ref.accepted == 0 && r.tracePower.empty());
            return ref;
        }
        const double peak = *std::max_element(ref.trace.begin(), ref.trace.end());
        double maxErr = 0.0;
        for (size_t m = 0; m < ref.trace.size(); ++m) {
            maxErr = std::max(maxErr, std::fabs(r.tracePower[m] - ref.trace[m]));
            maxErr = std::max(maxErr, std::fabs(r.signalPower[m] - ref.signal[m]));
            maxErr = std::max(maxErr, std::fabs(r.noisePower[m] - ref.noise[m]));
        }
        if (maxErr / peak >= 1e-10) std::printf("  %s: max relative difference %.3g\n", what, maxErr / peak);
        CHECK(maxErr / peak < 1e-10);
        return ref;
    };
    auto countStatus = [](const SigcorReference& ref, segy::SigcorPairStatus status) {
        return std::count_if(ref.pairs.begin(), ref.pairs.end(),
                             [status](const segy::SigcorPair& q) { return q.status == status; });
    };
    segy::SigcorParams p; // the reference defaults: NSKIP 3, IRANSK 2, CCMIN 0.65, SHMAX 20 ms, beta 5
    SigcorSynthetic noisy = makeSigcorSynthetic(traces, samples, dt, 30.0, 0.4, 1.0, 0.75, 41);
    check(noisy, p, 100, 299, "defaults");
    // Fixed decorrelated patterns avoid implementation-defined normal draws
    // and keep both status paths covered across standard libraries.
    SigcorSynthetic mixedPatterns;
    mixedPatterns.traces = traces;
    mixedPatterns.samples = samples;
    mixedPatterns.data.assign(size_t(traces), std::vector<float>(size_t(samples), 0.0f));
    for (int tr = 0; tr < traces; ++tr) {
        uint32_t state = tr % 2 == 0 ? 0x12345678u : 0x9abcdef0u;
        for (float& sample : mixedPatterns.data[size_t(tr)]) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            sample = (state & 1u) != 0 ? 1.0f : -1.0f;
        }
    }
    p.removeDc = false;
    p.nskip = 1;
    p.iransk = 0;
    SigcorReference ref = check(mixedPatterns, p, 100, 299, "same-pattern pairs, accepted");
    CHECK(ref.accepted == traces - 2);
    p.nskip = 2;
    ref = check(mixedPatterns, p, 100, 299, "decorrelated pairs, low correlation");
    CHECK(ref.accepted == 0 && countStatus(ref, segy::SigcorPairStatus::LowCorrelation) == traces - 3);
    p = segy::SigcorParams{};
    p.removeDc = false;
    p.normalise = false;
    p.ccmin = 0.3;
    check(noisy, p, 100, 299, "no DC removal, no normalisation");
    p = segy::SigcorParams{};
    p.nskip = 0;
    p.iransk = 0;
    p.shmaxMs = 6.0; // 3 samples
    SigcorSynthetic dipping = makeSigcorSynthetic(traces, samples, dt, 30.0, 2.5, 1.0, 0.3, 42);
    ref = check(dipping, p, 50, 177, "adjacent traces, lags near the limit");
    CHECK(ref.accepted > 10 && countStatus(ref, segy::SigcorPairStatus::AtShiftLimit) > 10);
    p = segy::SigcorParams{};
    SigcorSynthetic steep = makeSigcorSynthetic(traces, samples, dt, 30.0, 4.0, 1.0, 0.0, 43);
    ref = check(steep, p, 100, 299, "steep dip (mostly at SHMAX)");
    CHECK(countStatus(ref, segy::SigcorPairStatus::AtShiftLimit) > 5);
}

void testSigcorEstimates() {
    section("Signal/Noise: SIGCOR pairs, shifts, signal/noise split, SPECTR == AUTCOR, rejections");
    const double dt = 0.002; // 2 ms, Nyquist 250 Hz
    const int traces = 120, samples = 600;
    auto fetchFrom = [](const SigcorSynthetic& syn) {
        return [&syn](int64_t idx, float* out) {
            std::copy(syn.data[size_t(idx)].begin(), syn.data[size_t(idx)].end(), out);
        };
    };

    // 1. Noise-free, dip 0.4 samples/trace, NSKIP 2 without variation (pair
    //    distance 3): every lag is 1.2 samples = 2.4 ms, signal ~= trace.
    SigcorSynthetic clean = makeSigcorSynthetic(traces, samples, dt, 30.0, 0.4, 1.0, 0.0, 11);
    segy::SigcorParams p;
    p.nskip = 2;
    p.iransk = 0;
    segy::SigcorResult r = segy::computeSigcor(fetchFrom(clean), samples, 0, traces, 150, 450, dt * 1e6, p);
    CHECK(r.error.empty());
    CHECK(r.pairsTotal == traces - 3);
    CHECK(r.pairs.front().earlierTrace == 0 && r.pairs.front().currentTrace == 3);
    CHECK(r.pairs.back().currentTrace == traces - 1);
    CHECK(r.pairsUsed == r.pairsTotal);
    CHECK_NEAR(r.shiftMeanMs, 2.4, 0.15);
    CHECK(r.shiftSigmaMs < 0.15);
    CHECK(std::all_of(r.pairs.begin(), r.pairs.end(), [](const segy::SigcorPair& q) { return q.appliedLag == 1; }));
    CHECK(r.fftLength == 512);
    size_t peak = 0;
    for (size_t m = 0; m < r.tracePower.size(); ++m) if (r.tracePower[m] > r.tracePower[peak]) peak = m;
    CHECK(r.frequencyHz[peak] > 15.0f && r.frequencyHz[peak] < 45.0f);
    CHECK(r.signalPower[peak] / r.tracePower[peak] > 0.9);

    // IRANSK 2 around NSKIP 3: distances 2..6, lags 0.8..2.4 samples.
    p.nskip = 3;
    p.iransk = 2;
    r = segy::computeSigcor(fetchFrom(clean), samples, 0, traces, 150, 450, dt * 1e6, p);
    int minDistance = 99, maxDistance = 0;
    for (const segy::SigcorPair& q : r.pairs) {
        minDistance = std::min<int>(minDistance, int(q.currentTrace - q.earlierTrace));
        maxDistance = std::max<int>(maxDistance, int(q.currentTrace - q.earlierTrace));
        CHECK(q.currentTrace - q.earlierTrace == q.actualSkip + 1);
    }
    CHECK(minDistance == 2 && maxDistance == 6);
    CHECK_NEAR(r.shiftMeanMs, 3.2, 0.3);
    CHECK(r.shiftSigmaMs > 0.8 && r.shiftSigmaMs < 1.5); // uniform over {1.6 .. 4.8} ms: 1.13

    // 2. Signal + white noise, dip of exactly 1 sample per trace (an exact
    //    whole-sample alignment), no DC removal or normalisation: above the
    //    Ricker's band signal ~ 0 and noise = sigma^2 * sum of w^2 over the
    //    overlap (half of the two traces' noise difference, squared).
    const double sigma = 0.3;
    SigcorSynthetic noisy = makeSigcorSynthetic(traces, samples, dt, 30.0, 1.0, 1.0, sigma, 12);
    p.nskip = 2;
    p.iransk = 0;
    p.removeDc = false;
    p.normalise = false;
    p.ccmin = 0.3;
    r = segy::computeSigcor(fetchFrom(noisy), samples, 0, traces, 150, 450, dt * 1e6, p);
    CHECK(r.pairsUsed > traces / 2);
    CHECK(std::all_of(r.pairs.begin(), r.pairs.end(), [](const segy::SigcorPair& q) {
        return q.status != segy::SigcorPairStatus::Accepted || q.appliedLag == 3;
    }));
    std::vector<double> w = segy::kaiserWindow(300, p.kaiserBeta);
    double windowPower = 0.0;
    for (int t = 0; t < 297; ++t) windowPower += w[size_t(t)] * w[size_t(t)];
    double noiseHigh = 0.0, signalHigh = 0.0;
    int count = 0;
    for (size_t m = 0; m < r.frequencyHz.size(); ++m) {
        if (r.frequencyHz[m] < 120.0f || r.frequencyHz[m] > 240.0f) continue;
        noiseHigh += r.noisePower[m];
        signalHigh += r.signalPower[m];
        ++count;
    }
    noiseHigh /= count;
    signalHigh /= count;
    CHECK_NEAR(noiseHigh / (sigma * sigma * windowPower), 1.0, 0.15);
    CHECK(std::fabs(signalHigh) < 0.1 * noiseHigh);
    size_t at30 = size_t(std::lround(30.0 / r.frequencyHz[1]));
    CHECK(r.signalPower[at30] > 5.0 * r.noisePower[at30]);
    // Noise = |X - Y|^2 / 2: never negative, and equal to trace - signal.
    bool consistent = true;
    for (size_t m = 0; m < r.noisePower.size(); ++m) {
        consistent = consistent && r.noisePower[m] >= 0.0 &&
                     std::fabs(r.noisePower[m] - (r.tracePower[m] - r.signalPower[m])) <= 1e-9 * r.tracePower[peak];
    }
    CHECK(consistent);

    // 3. AUTCOR (time-domain averaging) gives the same spectra as SPECTR on
    //    a twice-as-fine grid: n = 300 -> SPECTR 512, AUTCOR 1024 points.
    p = segy::SigcorParams{};
    p.ccmin = 0.3;
    segy::SigcorResult spectr = segy::computeSigcor(fetchFrom(noisy), samples, 0, traces, 150, 450, dt * 1e6, p);
    p.option = segy::SigcorOption::Autcor;
    segy::SigcorResult autcor = segy::computeSigcor(fetchFrom(noisy), samples, 0, traces, 150, 450, dt * 1e6, p);
    CHECK(autcor.tracePower.size() == 2 * spectr.tracePower.size() - 1);
    CHECK(autcor.pairsUsed == spectr.pairsUsed && spectr.pairsUsed > 0);
    double maxRel = 0.0;
    double tracePeak = *std::max_element(spectr.tracePower.begin(), spectr.tracePower.end());
    for (size_t m = 0; m < spectr.tracePower.size(); ++m) {
        maxRel = std::max(maxRel, std::fabs(autcor.tracePower[2 * m] - spectr.tracePower[m]) / tracePeak);
        maxRel = std::max(maxRel, std::fabs(autcor.signalPower[2 * m] - spectr.signalPower[m]) / tracePeak);
        maxRel = std::max(maxRel, std::fabs(autcor.noisePower[2 * m] - spectr.noisePower[m]) / tracePeak);
    }
    CHECK(maxRel < 1e-9);
    CHECK_NEAR(autcor.frequencyHz[2], spectr.frequencyHz[1], 1e-4);

    // 4. Pure noise: CCMIN 0.65 rejects (nearly) every pair. Steep dip
    //    beyond SHMAX: maxima at the limit.
    p = segy::SigcorParams{};
    SigcorSynthetic noiseOnly = makeSigcorSynthetic(traces, samples, dt, 30.0, 0.0, 0.0, 1.0, 13);
    r = segy::computeSigcor(fetchFrom(noiseOnly), samples, 0, traces, 150, 450, dt * 1e6, p);
    CHECK(r.pairsLowCorrelation + r.pairsAtShiftLimit > r.pairsTotal * 9 / 10);
    SigcorSynthetic steep = makeSigcorSynthetic(traces, samples, dt, 30.0, 4.0, 1.0, 0.0, 14);
    p.shmaxMs = 10.0; // 5 samples, true lags 8..24
    r = segy::computeSigcor(fetchFrom(steep), samples, 0, traces, 150, 450, dt * 1e6, p);
    CHECK(r.pairsAtShiftLimit > r.pairsTotal / 2);
    // Dead traces: no finite correlation.
    SigcorSynthetic dead = makeSigcorSynthetic(10, samples, dt, 30.0, 0.0, 0.0, 0.0, 15);
    r = segy::computeSigcor(fetchFrom(dead), samples, 0, 10, 150, 450, dt * 1e6, segy::SigcorParams{});
    CHECK(r.pairsTotal > 0 && r.pairsDead == r.pairsTotal && r.tracePower.empty() && r.error.empty());

    // 5. Bad parameters: an error, nothing computed. Too few traces: no pairs.
    p = segy::SigcorParams{};
    p.iransk = 4; // > NSKIP 3
    CHECK(!segy::computeSigcor(fetchFrom(clean), samples, 0, traces, 150, 450, dt * 1e6, p).error.empty());
    p = segy::SigcorParams{};
    p.shmaxMs = 0.9; // < half a sample
    CHECK(!segy::computeSigcor(fetchFrom(clean), samples, 0, traces, 150, 450, dt * 1e6, p).error.empty());
    p = segy::SigcorParams{}; // SHMAX 10 samples: the gate needs 23
    CHECK(!segy::computeSigcor(fetchFrom(clean), samples, 0, traces, 150, 172, dt * 1e6, p).error.empty());
    CHECK(segy::computeSigcor(fetchFrom(clean), samples, 0, traces, 150, 173, dt * 1e6, p).error.empty());
    p.iransk = 0;
    r = segy::computeSigcor(fetchFrom(clean), samples, 0, 4, 150, 450, dt * 1e6, p); // distance 4 needs 5 traces
    CHECK(r.error.empty() && r.pairsTotal == 0 && r.tracePower.empty());

    // 6. maxPairs: an even subset of the candidate pairs, in trace order;
    //    the trace offset carries through to the pair indices.
    p = segy::SigcorParams{};
    p.maxPairs = 10;
    r = segy::computeSigcor(fetchFrom(clean), samples, 20, traces, 150, 450, dt * 1e6, p);
    CHECK(r.pairsTotal == 10 && r.pairsCandidate > 90);
    bool ordered = true;
    for (size_t i = 1; i < r.pairs.size(); ++i) ordered = ordered && r.pairs[i].currentTrace > r.pairs[i - 1].currentTrace;
    CHECK(ordered && r.pairs.front().earlierTrace >= 20);
}

void testXfSpectrum() {
    section("x-F: frequency grid in whole us-as-mHz steps, peak of a sine, DC removed");
    segy::XfGrid grid = segy::makeXfGrid(1000, 4000.0); // 4 ms, Nyquist 125 Hz
    CHECK(grid.fftLength == 1024);
    CHECK(grid.binIntervalUs == 244); // 0.2441 Hz rounded to 244 mHz
    CHECK(grid.bins == 513);           // 0..124.928 Hz
    CHECK((grid.bins - 1) * grid.binIntervalUs <= 125000);

    // SEG-Y's int16 sample count: a long, finely sampled gate is coarsened to fit.
    segy::XfGrid big = segy::makeXfGrid(60000, 125.0); // Nyquist 4000 Hz
    CHECK(big.bins <= 32767);
    CHECK(big.binIntervalUs == 123);
    CHECK(segy::makeXfGrid(1, 4000.0).bins == 0);

    const double pi = 3.14159265358979323846;
    std::vector<float> x(1000);
    for (int i = 0; i < 1000; ++i) x[size_t(i)] = float(5.0 + std::sin(2.0 * pi * 30.0 * i * 0.004));
    std::vector<float> window = segy::cosineSquaredWindow(1000, 80.0);
    std::vector<float> amp(size_t(grid.bins));
    segy::xfAmplitudeSpectrum(x.data(), 1000, window, grid, amp.data());
    size_t peak = size_t(std::max_element(amp.begin(), amp.end()) - amp.begin());
    CHECK_NEAR(peak * grid.binIntervalUs / 1000.0, 30.0, 0.3);
    CHECK(amp[0] < 0.01f * amp[peak]); // the +5 offset is removed
}

void testFk() {
    section("F-K: gather splitting, sliding panels, a dipping event lands at k = f * p");
    std::vector<int32_t> keys = {7, 7, 7, 9, 9, 4, 4, 4, 4};
    std::vector<segy::FkPanel> g = segy::splitIntoGathers(keys, 100, 3);
    CHECK(g.size() == 2); // the 2-trace run is dropped
    CHECK(g[0].start == 100 && g[0].end == 103);
    CHECK(g[1].start == 105 && g[1].end == 109);
    std::vector<segy::FkPanel> s = segy::slidingPanels(0, 1000, 256);
    CHECK(s.front().start == 0 && s.front().end == 256);
    CHECK(s[1].start == 128);
    CHECK(s.back().end == 1000);
    CHECK(segy::slidingPanels(10, 50, 256).size() == 1);

    // 64 traces, 4 ms, a 30 Hz Ricker event that is 0.5 samples (2 ms)
    // later on every next trace: at 30 Hz it sits at k = 30 * 0.002 = 0.06
    // cycles/trace -- positive, by the sign convention.
    const double dt = 0.004;
    SigcorSynthetic syn = makeSigcorSynthetic(64, 500, dt, 30.0, 0.5, 1.0, 0.0, 21);
    auto fetch = [&syn](int64_t idx, float* out) {
        std::copy(syn.data[size_t(idx)].begin(), syn.data[size_t(idx)].end(), out);
    };
    segy::FkResult fk = segy::computeFk(fetch, 500, {{0, 64}}, 50, 450, dt * 1e6);
    CHECK(fk.panelsUsed == 1);
    CHECK(fk.wavenumbers == 64);
    CHECK(fk.frequencies == 257); // 512-point time FFT
    const int row = int(std::lround(30.0 / fk.frequencyStepHz));
    int best = 0;
    for (int col = 0; col < fk.wavenumbers; ++col) {
        if (fk.db[size_t(row * fk.wavenumbers + col)] > fk.db[size_t(row * fk.wavenumbers + best)]) best = col;
    }
    const double k = double(best - fk.wavenumbers / 2) / fk.wavenumbers;
    CHECK_NEAR(k, 0.06, 1.0 / 64.0);

    // Averaging over two gathers keeps the same grid and peak.
    segy::FkResult two = segy::computeFk(fetch, 500, {{0, 32}, {32, 64}}, 50, 450, dt * 1e6);
    CHECK(two.panelsUsed == 2);
    CHECK(two.wavenumbers == 32);
    CHECK(segy::computeFk(fetch, 500, {}, 50, 450, dt * 1e6).panelsUsed == 0);

    // An explicit trace order: the same gather reversed puts the event at -k.
    segy::FkPanel reversed{0, 64, {}};
    for (int64_t i = 63; i >= 0; --i) reversed.traces.push_back(i);
    segy::FkResult flipped = segy::computeFk(fetch, 500, {reversed}, 50, 450, dt * 1e6);
    int bestFlipped = 0;
    for (int col = 0; col < flipped.wavenumbers; ++col) {
        if (flipped.db[size_t(row * flipped.wavenumbers + col)] > flipped.db[size_t(row * flipped.wavenumbers + bestFlipped)]) {
            bestFlipped = col;
        }
    }
    CHECK_NEAR(double(bestFlipped - flipped.wavenumbers / 2) / flipped.wavenumbers, -0.06, 1.0 / 64.0);
}

void testTraceDerivative() {
    section("Filter: trace differentiation/integration, full and fractional");
    // 20 Hz sine, 2 ms, 1000 samples; check the middle (no edge effects).
    const double pi = 3.14159265358979323846, f = 20.0, dt = 0.002, w = 2.0 * pi * f;
    auto sine = [&](double phase) {
        std::vector<float> x(1000);
        for (int i = 0; i < 1000; ++i) x[size_t(i)] = float(std::sin(w * i * dt + phase));
        return x;
    };
    auto maxErr = [&](const std::vector<float>& got, double scale, double phase) {
        double err = 0.0;
        for (int i = 300; i < 700; ++i) err = std::max(err, std::fabs(got[size_t(i)] / scale - std::sin(w * i * dt + phase)));
        return err;
    };
    // d/dt sin(wt) = w cos(wt) = w sin(wt + 90 deg).
    std::vector<float> x = sine(0.0);
    segy::traceDerivative(x, dt * 1e6, 6.0206);
    CHECK(maxErr(x, w, pi / 2) < 0.02);
    // Integral of sin(wt) = -cos(wt) / w = sin(wt - 90 deg) / w.
    x = sine(0.0);
    segy::traceDerivative(x, dt * 1e6, -6.0206);
    CHECK(maxErr(x, 1.0 / w, -pi / 2) < 0.02);
    // Half derivative: amplitude sqrt(w), phase +45 degrees.
    x = sine(0.0);
    segy::traceDerivative(x, dt * 1e6, 3.0103);
    CHECK(maxErr(x, std::sqrt(w), pi / 4) < 0.02);
    // Differentiate, then integrate: the original comes back. Input: a
    // band-limited Ricker series with its mean (f = 0) removed first, since
    // DC is lost by differentiation and can't be restored.
    {
        SigcorSynthetic syn = makeSigcorSynthetic(1, 1000, dt, 25.0, 0.0, 1.0, 0.0, 31);
        std::vector<float> original = syn.data[0];
        double mean = 0.0;
        for (float v : original) mean += v;
        mean /= double(original.size());
        for (float& v : original) v -= float(mean);
        std::vector<float> roundTrip = original;
        segy::traceDerivative(roundTrip, dt * 1e6, 6.0206);
        segy::traceDerivative(roundTrip, dt * 1e6, -6.0206);
        double peak = 0.0, err = 0.0;
        for (int i = 100; i < 900; ++i) {
            peak = std::max(peak, double(std::fabs(original[size_t(i)])));
            err = std::max(err, double(std::fabs(roundTrip[size_t(i)] - original[size_t(i)])));
        }
        CHECK(err < 0.01 * peak);
        // Same the other way round (integrate, then differentiate).
        roundTrip = original;
        segy::traceDerivative(roundTrip, dt * 1e6, -6.0206);
        segy::traceDerivative(roundTrip, dt * 1e6, 6.0206);
        err = 0.0;
        for (int i = 100; i < 900; ++i) err = std::max(err, double(std::fabs(roundTrip[size_t(i)] - original[size_t(i)])));
        CHECK(err < 0.01 * peak);
    }
    // 0 dB/octave: untouched.
    x = sine(0.0);
    std::vector<float> same = x;
    segy::traceDerivative(x, dt * 1e6, 0.0);
    CHECK(x == same);
}

void testTraceHeaderDefinitions() {
    section("Trace Inspector: header definitions tile bytes 1-240; field reading in both byte orders");
    for (segy::HeaderStandard standard :
         {segy::HeaderStandard::ShellV21, segy::HeaderStandard::SegyRev1, segy::HeaderStandard::SegyRev2}) {
        const std::vector<segy::HeaderFieldDef>& fields = segy::traceHeaderDefinition(standard);
        int next = 1;
        bool tiles = true;
        for (const segy::HeaderFieldDef& f : fields) {
            tiles = tiles && f.firstByte == next && f.size > 0;
            next = f.firstByte + f.size;
        }
        CHECK(tiles);
        CHECK(next == 241);
    }
    uint8_t header[240] = {};
    header[20] = 0x00; header[21] = 0x01; header[22] = 0xE2; header[23] = 0x40; // CDP (21-24) = 123456
    header[70] = 0xFF; header[71] = 0xF6;                                    // coordinate scalar (71-72) = -10
    CHECK(segy::readHeaderInt(header, 21, 4, true) == 123456);
    CHECK(segy::readHeaderInt(header, 71, 2, true) == -10);
    CHECK(segy::readHeaderInt(header, 71, 2, false) == int16_t(0xF6FF));
    const std::vector<segy::HeaderFieldDef>& rev2 = segy::traceHeaderDefinition(segy::HeaderStandard::SegyRev2);
    std::memcpy(header + 232, "SEG00000", 8);
    CHECK(segy::formatHeaderField(header, rev2.back(), true) == "SEG00000");
    CHECK(segy::formatHeaderField(header, segy::traceHeaderDefinition(segy::HeaderStandard::SegyRev1).back(), true) ==
          "5345473030303030");
}

void testCrossCorrelationAndSidePeak() {
    section("Correlation: asymmetric lag window, cross-correlation shift, nearest side peak");
    const double pi = 3.14159265358979323846;
    // A sine with a 20-sample period: side peaks at +-20, value about (n - 20) / n.
    const int n = 400;
    std::vector<float> sine(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) sine[size_t(i)] = float(std::sin(2.0 * pi * i / 20.0));
    std::vector<float> c = segy::normalizedCrossCorrelation(sine.data(), sine.data(), n, -30, 50);
    CHECK(c.size() == 81);
    CHECK_NEAR(c[30], 1.0, 1e-6); // lag 0
    // Matches the one-sided autocorrelation for positive lags.
    std::vector<float> r = segy::normalizedAutocorrelation(sine.data(), n, 50);
    CHECK_NEAR(c[30 + 37], r[37], 1e-6);
    CHECK_NEAR(c[30 - 13], r[13], 1e-6); // symmetric: r[-k] = r[k]
    const double peak = segy::nearestSidePeakLag(c, -30, 0.5);
    CHECK_NEAR(std::fabs(peak), 20.0, 0.1);
    CHECK(std::isnan(segy::nearestSidePeakLag(c, -30, 0.99))); // side peak below the threshold
    // b = a delayed by 7 samples: the cross-correlation peaks at +7.
    std::vector<float> a(300, 0.0f), b(300, 0.0f);
    std::mt19937 rng(3);
    std::normal_distribution<float> g(0.0f, 1.0f);
    for (int i = 0; i < 293; ++i) a[size_t(i)] = g(rng);
    for (int i = 0; i < 293; ++i) b[size_t(i + 7)] = a[size_t(i)];
    std::vector<float> x = segy::normalizedCrossCorrelation(a.data(), b.data(), 300, -20, 20);
    const int best = int(std::max_element(x.begin(), x.end()) - x.begin()) - 20;
    CHECK(best == 7);
    // White noise: no side peak reaches 0.5.
    std::vector<float> noise = segy::normalizedCrossCorrelation(a.data(), a.data(), 300, -40, 40);
    CHECK(std::isnan(segy::nearestSidePeakLag(noise, -40, 0.5)));
}

void testDepthConversion() {
    // Constant interval velocity 2000 m/s, 4 ms: 1 s TWT = 1000 m.
    std::vector<float> constant(1001, 2000.0f);
    segy::TimeDepthMap map = segy::buildTimeDepthMap(constant.data(), 1001, 0.004, false, segy::VelocityType::Interval);
    CHECK_NEAR(map.depthAt(1.0), 1000.0, 1e-6);
    CHECK_NEAR(map.timeAt(500.0), 0.5, 1e-9);
    CHECK_NEAR(map.depthAt(5.0), 5000.0, 1e-6); // past the end: the tail velocity
    // Two layers: 1500 m/s to 1 s, then 2500 m/s. 2 s TWT = 750 + 1250 m.
    const int n = 751;
    const double dt = 0.004;
    std::vector<float> rms(n), average(n), interval(n);
    for (int i = 0; i < n; ++i) {
        const double t = i * dt;
        interval[size_t(i)] = t <= 1.0 + 1e-9 ? 1500.0f : 2500.0f;
        const double z = 750.0 * std::min(t, 1.0) + 1250.0 * std::max(0.0, t - 1.0);
        average[size_t(i)] = i == 0 ? 1500.0f : float(2.0 * z / t);
        const double sum = 1500.0 * 1500.0 * std::min(t, 1.0) + 2500.0 * 2500.0 * std::max(0.0, t - 1.0);
        rms[size_t(i)] = i == 0 ? 1500.0f : float(std::sqrt(sum / t));
    }
    for (auto [trace, type] : {std::pair{&interval, segy::VelocityType::Interval},
                               std::pair{&average, segy::VelocityType::Average},
                               std::pair{&rms, segy::VelocityType::Rms}}) {
        segy::TimeDepthMap m = segy::buildTimeDepthMap(trace->data(), n, dt, false, type);
        CHECK_NEAR(m.depthAt(1.0), 750.0, 0.5);
        CHECK_NEAR(m.depthAt(2.0), 2000.0, 0.5);
        CHECK_NEAR(m.timeAt(2000.0), 2.0, 1e-3);
    }
    // Velocity in depth: 2000 m/s every 5 m -- 1000 m is 1 s TWT.
    std::vector<float> inDepth(401, 2000.0f);
    segy::TimeDepthMap depthMap = segy::buildTimeDepthMap(inDepth.data(), 401, 5.0, true, segy::VelocityType::Interval);
    CHECK_NEAR(depthMap.timeAt(1000.0), 1.0, 1e-9);
    std::string error;
    CHECK(segy::buildTimeDepthMap(inDepth.data(), 401, 5.0, true, segy::VelocityType::Rms, &error).time.empty());
    CHECK(!error.empty());
    // A spike at 1 s goes to 1000 m and back to 1 s.
    std::vector<float> timeTrace(1001, 0.0f);
    timeTrace[250] = 1.0f;
    std::vector<float> depthTrace(301), back(1001);
    segy::convertTrace(timeTrace.data(), 1001, 0.004, map, true, depthTrace.data(), 301, 8.0);
    const auto peakAt = [](const std::vector<float>& v) { return int(std::max_element(v.begin(), v.end()) - v.begin()); };
    CHECK(peakAt(depthTrace) == 125); // 1000 m / 8 m
    segy::convertTrace(depthTrace.data(), 301, 8.0, map, false, back.data(), 1001, 0.004);
    CHECK(peakAt(back) == 250);
    // CDP interpolation: halfway, and the nearest outside the range.
    std::vector<std::vector<float>> velocities = {std::vector<float>(3, 1000.0f), std::vector<float>(3, 2000.0f)};
    float v[3];
    segy::interpolateVelocity({100, 200}, velocities, 150, 3, v);
    CHECK_NEAR(v[1], 1500.0, 1e-3);
    segy::interpolateVelocity({100, 200}, velocities, 50, 3, v);
    CHECK_NEAR(v[1], 1000.0, 1e-3);
    segy::interpolateVelocity({100, 200}, velocities, 900, 3, v);
    CHECK_NEAR(v[1], 2000.0, 1e-3);
}

// One-sided data (velocities, instantaneous frequency) spans the whole
// colour scale; bipolar data keeps zero in the middle.
// Trapezoid weights and a filtered tone; Butterworth with its own slope per side.
void testBandpassShapes() {
    const double kPi = 3.14159265358979323846;
    const segy::OrmsbyParams o{5.0, 10.0, 50.0, 70.0};
    CHECK_NEAR(segy::ormsbyWeight(2.0, o), 0.0, 1e-12);
    CHECK_NEAR(segy::ormsbyWeight(7.5, o), 0.5, 1e-12);
    CHECK_NEAR(segy::ormsbyWeight(30.0, o), 1.0, 1e-12);
    CHECK_NEAR(segy::ormsbyWeight(60.0, o), 0.5, 1e-12);
    CHECK_NEAR(segy::ormsbyWeight(80.0, o), 0.0, 1e-12);
    // Amplitude of a filtered tone (2 ms, 4000 samples) in the trace's middle.
    auto toneGain = [&](double f, auto&& filter) {
        std::vector<float> x(4000);
        for (size_t i = 0; i < x.size(); ++i) x[i] = float(std::sin(2.0 * kPi * f * double(i) * 0.002));
        filter(x);
        double sum = 0.0; // RMS x sqrt(2): the sampled peak misses the true one at 10 samples/cycle
        for (size_t i = 1000; i < 3000; ++i) sum += double(x[i]) * x[i];
        return std::sqrt(2.0 * sum / 2000.0);
    };
    auto ormsby = [&](std::vector<float>& x) { segy::ormsbyFilter(x, 2000.0, o); };
    CHECK_NEAR(toneGain(30.0, ormsby), 1.0, 0.02);
    CHECK_NEAR(toneGain(60.0, ormsby), 0.5, 0.03);
    CHECK(toneGain(100.0, ormsby) < 0.02);
    // Low cut order 2 at 10 Hz, high cut order 6 at 50 Hz (fs 500): after
    // filtfilt the gain is |H|^2, so 0.5 at each corner, 1/(1 + 2^4) an
    // octave below the low corner and 1/(1 + 2^12) an octave above the high one.
    segy::ButterworthBandParams b{10.0, 50.0, 4};
    b.lowOrder = 2;
    b.highOrder = 6;
    const std::vector<segy::Biquad> sos = segy::designButterworthBand(b, 500.0);
    CHECK(sos.size() == 4); // 1 highpass + 3 lowpass sections
    auto butter = [&](std::vector<float>& x) { segy::sosFiltFilt(sos, x); };
    CHECK_NEAR(toneGain(10.0, butter), 0.5, 0.02);
    CHECK_NEAR(toneGain(5.0, butter), 1.0 / 17.0, 0.01);
    CHECK_NEAR(toneGain(50.0, butter), 0.5, 0.02);
    CHECK(toneGain(100.0, butter) < 0.002);
}

// Sparse reflectivity convolved with a 25 Hz ricker rotated by +40 degrees:
// the scan should find the rotation back, -40 (both measures, and agreement).
void testPhaseScan() {
    const double kPi = 3.14159265358979323846;
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> uni(0.0, 1.0);
    std::vector<float> wavelet(101);
    for (int i = 0; i < 101; ++i) {
        const double a = kPi * 25.0 * (i - 50) * 0.004;
        wavelet[size_t(i)] = float((1.0 - 2.0 * a * a) * std::exp(-a * a));
    }
    segy::phaseRotate(wavelet, 40.0);
    segy::PhaseScanSums sums;
    for (int t = 0; t < 40; ++t) {
        std::vector<double> refl(800, 0.0);
        for (double& r : refl) if (uni(rng) < 0.03) r = uni(rng) < 0.5 ? -(0.3 + uni(rng)) : 0.3 + uni(rng);
        std::vector<float> trace(800, 0.0f);
        for (int i = 0; i < 800; ++i) {
            if (refl[size_t(i)] == 0.0) continue;
            for (int k = 0; k < 101; ++k) {
                const int j = i + k - 50;
                if (j >= 0 && j < 800) trace[size_t(j)] += float(refl[size_t(i)] * wavelet[size_t(k)]);
            }
        }
        for (float& v : trace) v *= float(1 + t); // loudness varies along the line
        segy::addPhaseScanTrace(sums, trace);
    }
    const segy::PhaseScanResult r = segy::finishPhaseScan(sums);
    CHECK(r.valid);
    CHECK_NEAR(r.kurtosisAngle, -40.0, 6.0);
    CHECK_NEAR(r.entropyAngle, -40.0, 6.0);
    CHECK_NEAR(r.agreementAngle, -40.0, 6.0);
    CHECK(r.spreadDeg < 10.0);
    std::printf("   phase scan of a +40 degree wavelet: kurtosis %.1f, entropy %.1f, agreement %.1f\n",
                r.kurtosisAngle, r.entropyAngle, r.agreementAngle);
    // The analytic kurtosis equals the directly computed one at an angle.
    segy::PhaseScanSums one;
    std::vector<float> x(256);
    for (size_t i = 0; i < x.size(); ++i) x[i] = float(std::sin(0.3 * double(i)) + (i == 100 ? 4.0 : 0.0));
    segy::addPhaseScanTrace(one, x);
    const segy::PhaseScanResult rr = segy::finishPhaseScan(one);
    std::vector<float> rot = x;
    segy::phaseRotate(rot, rr.anglesDeg[120]);
    double s2 = 0.0, s4 = 0.0;
    for (float v : rot) { s2 += double(v) * v; s4 += double(v) * v * v * v; }
    CHECK_NEAR(rr.kurtosis[120], double(rot.size()) * s4 / (s2 * s2), 1e-3 * rr.kurtosis[120]);
}

void testMutes() {
    std::vector<float> x = {0, 0, 0, 1, -2, 0, 3, 0, 0};
    const segy::LiveRange r = segy::liveRange(x.data(), x.size());
    CHECK(r.first == 3 && r.last == 6);
    std::vector<float> y(9, 5.0f);
    segy::applyMute(y.data(), y.size(), r);
    CHECK(y[2] == 0.0f && y[3] == 5.0f && y[5] == 5.0f && y[6] == 5.0f && y[7] == 0.0f);
    std::vector<float> dead(5, 0.0f), z(5, 1.0f);
    segy::applyMute(z.data(), z.size(), segy::liveRange(dead.data(), dead.size()));
    CHECK(z == dead);
}

void testEffectiveClip() {
    segy::ManualClip none;
    segy::ManualClip v = segy::effectiveClip(none, 1500.0f, 4500.0f, nullptr);
    CHECK(v.enabled);
    CHECK_NEAR(v.center, 3000.0f, 1e-3);
    CHECK_NEAR(v.posMagnitude, 1500.0f, 1e-3);
    CHECK_NEAR(v.negMagnitude, 1500.0f, 1e-3);
    segy::ManualClip neg = segy::effectiveClip(none, -40.0f, 0.0f, nullptr);
    CHECK_NEAR(neg.center, -20.0f, 1e-4);
    CHECK(!segy::effectiveClip(none, -3.0f, 5.0f, nullptr).enabled); // bipolar: default clip
    segy::AmplitudeProcessing agc;
    agc.agcEnabled = true;
    CHECK(!segy::effectiveClip(none, 0.0f, 125.0f, &agc).enabled);     // AGC output is bipolar
    segy::ManualClip manual{true, 2.0f, 3.0f, 0.0f};
    CHECK_NEAR(segy::effectiveClip(manual, 1500.0f, 4500.0f, nullptr).posMagnitude, 2.0f, 1e-6);
    // Range <-> clip round trips, both kinds.
    for (auto range : {std::pair<float, float>{-3.0f, 5.0f}, {0.0f, 125.0f}, {1500.0f, 4500.0f}, {-40.0f, -10.0f}}) {
        segy::ManualClip c = segy::clipFromRange(range.first, range.second);
        float lo = 0.0f, hi = 0.0f;
        segy::clipToRange(c, &lo, &hi);
        CHECK_NEAR(lo, range.first, 1e-3);
        CHECK_NEAR(hi, range.second, 1e-3);
    }
    CHECK(segy::clipFromRange(-3.0f, 5.0f).center == 0.0f);
}

void testProcessing() {
    const double kPi = 3.14159265358979323846;
    auto ricker = [kPi](double t, double f) {
        const double a = kPi * f * t;
        return (1.0 - 2.0 * a * a) * std::exp(-a * a);
    };
    // Complex trace of a 20 Hz cosine (4 ms, 1000 samples, tapered ends
    // excluded): envelope 1, phase = 2 pi f t, frequency 20 Hz.
    const int n = 1000;
    const double dt = 0.004, f0 = 20.0;
    std::vector<float> cosine(n);
    for (int i = 0; i < n; ++i) cosine[size_t(i)] = float(std::cos(2.0 * kPi * f0 * i * dt));
    std::vector<float> env = cosine, phase = cosine, freq = cosine;
    segy::envelope(env);
    segy::instantaneousPhase(phase);
    segy::instantaneousFrequency(freq, 4000.0);
    double worstEnv = 0.0, worstPhase = 0.0, worstFreq = 0.0;
    for (int i = 100; i < n - 100; ++i) {
        worstEnv = std::max(worstEnv, std::fabs(env[size_t(i)] - 1.0));
        double expected = std::fmod(360.0 * f0 * i * dt + 180.0, 360.0) - 180.0;
        double diff = std::fabs(phase[size_t(i)] - expected);
        worstPhase = std::max(worstPhase, std::min(diff, 360.0 - diff));
        worstFreq = std::max(worstFreq, std::fabs(freq[size_t(i)] - f0));
    }
    CHECK(worstEnv < 0.01);
    CHECK(worstPhase < 1.0);
    CHECK(worstFreq < 0.3);
    // Phase rotation: +90 degrees turns cos into -sin; 180 flips polarity.
    std::vector<float> rotated = cosine;
    segy::phaseRotate(rotated, 90.0);
    double worstRot = 0.0;
    for (int i = 100; i < n - 100; ++i) {
        worstRot = std::max(worstRot, std::fabs(rotated[size_t(i)] + std::sin(2.0 * kPi * f0 * i * dt)));
    }
    CHECK(worstRot < 0.01);
    std::vector<float> flipped = cosine;
    segy::phaseRotate(flipped, 180.0);
    CHECK_NEAR(flipped[500], -cosine[500], 0.01);

    // Levinson against a hand-checked 3x3 Toeplitz system.
    std::vector<double> a = segy::levinsonSolve({4.0, 1.0, 0.5}, {1.0, 2.0, 3.0});
    // R a = g, R = [[4,1,.5],[1,4,1],[.5,1,4]]
    CHECK_NEAR(4.0 * a[0] + 1.0 * a[1] + 0.5 * a[2], 1.0, 1e-9);
    CHECK_NEAR(1.0 * a[0] + 4.0 * a[1] + 1.0 * a[2], 2.0, 1e-9);
    CHECK_NEAR(0.5 * a[0] + 1.0 * a[1] + 4.0 * a[2], 3.0, 1e-9);

    // Spiking decon of an AR(1) trace x(t) = s(t) + 0.8 x(t-1) gives back s.
    std::mt19937 rng(11);
    std::normal_distribution<double> g(0.0, 1.0);
    std::vector<float> s(4000), x(4000);
    for (size_t i = 0; i < s.size(); ++i) {
        s[i] = float(g(rng));
        x[i] = s[i] + (i > 0 ? 0.8f * x[i - 1] : 0.0f);
    }
    segy::DeconParams spiking;
    spiking.operatorMs = 20.0;
    spiking.gapMs = 4.0; // one sample
    spiking.whiteNoisePercent = 0.0;
    std::vector<float> y = x;
    segy::predictiveDeconvolution(y, 4000.0, spiking);
    double sy = 0.0, ss = 0.0, yy = 0.0;
    for (size_t i = 10; i < s.size(); ++i) {
        sy += double(s[i]) * y[i];
        ss += double(s[i]) * s[i];
        yy += double(y[i]) * y[i];
    }
    CHECK(sy / std::sqrt(ss * yy) > 0.99);

    // Whitening flattens a sloping spectrum inside the band: a ricker (peak
    // ~25 Hz) whitened over 10-60 Hz has nearly equal amplitude at 15 and 50 Hz.
    std::vector<float> wavelet(1024, 0.0f);
    for (int i = 0; i < 1024; ++i) wavelet[size_t(i)] = float(ricker((i - 512) * dt, 25.0));
    segy::WhiteningParams whitening;
    whitening.lowHz = 10.0;
    whitening.highHz = 60.0;
    whitening.smoothingHz = 5.0;
    std::vector<float> white = wavelet;
    segy::spectralWhitening(white, 4000.0, whitening);
    auto amplitudeAt = [&](const std::vector<float>& tr, double hz) {
        double re = 0.0, im = 0.0;
        for (size_t i = 0; i < tr.size(); ++i) {
            re += tr[i] * std::cos(2.0 * kPi * hz * i * dt);
            im -= tr[i] * std::sin(2.0 * kPi * hz * i * dt);
        }
        return std::sqrt(re * re + im * im);
    };
    const double before = amplitudeAt(wavelet, 50.0) / amplitudeAt(wavelet, 15.0);
    const double after = amplitudeAt(white, 50.0) / amplitudeAt(white, 15.0);
    CHECK(before < 0.6);
    CHECK(after > 0.8 && after < 1.25);
    CHECK(amplitudeAt(white, 110.0) < 0.05 * amplitudeAt(white, 30.0)); // outside the band: gone

    // f-k filter: a flat event passes, a 1000 m/s dip is removed (10 m
    // traces, reject below 1500 m/s; 15 Hz so the dip is not aliased).
    const int traces = 64, samples = 256;
    auto panelWith = [&](double slowness) { // s/m
        std::vector<std::vector<float>> panel(traces, std::vector<float>(samples));
        for (int t = 0; t < traces; ++t) {
            for (int i = 0; i < samples; ++i) {
                panel[size_t(t)][size_t(i)] = float(ricker((i - 128) * dt - slowness * 10.0 * (t - 32), 15.0));
            }
        }
        return panel;
    };
    auto energy = [](const std::vector<std::vector<float>>& panel) {
        double e = 0.0;
        for (const auto& tr : panel) for (float v : tr) e += double(v) * v;
        return e;
    };
    segy::FkFilterParams fk; // reject 0..1500 m/s
    fk.minVelocity = 0.0;
    fk.maxVelocity = 1500.0;
    fk.traceSpacing = 10.0;
    auto flat = panelWith(0.0), dipping = panelWith(1.0 / 1000.0);
    const double flatBefore = energy(flat), dipBefore = energy(dipping);
    segy::fkFilterPanel(flat, 4000.0, fk);
    segy::fkFilterPanel(dipping, 4000.0, fk);
    CHECK(energy(flat) / flatBefore > 0.95);
    CHECK(energy(dipping) / dipBefore < 0.05);
    CHECK_NEAR(segy::fkFilterWeight(30.0, 0.0, fk), 1.0, 1e-12);
    CHECK_NEAR(segy::fkFilterWeight(30.0, 30.0 / 1000.0, fk), 0.0, 1e-12); // 1000 m/s, inside the rejected range
    CHECK_NEAR(segy::fkFilterWeight(30.0, 30.0 / 1650.0, fk), 0.5, 1e-9);  // halfway up the taper (1500..1800)
    // Pass 800..1200 m/s: the 1000 m/s dip stays, the flat event goes.
    segy::FkFilterParams band;
    band.minVelocity = 800.0;
    band.maxVelocity = 1200.0;
    band.traceSpacing = 10.0;
    band.pass = true;
    auto flat2 = panelWith(0.0), dipping2 = panelWith(1.0 / 1000.0);
    segy::fkFilterPanel(flat2, 4000.0, band);
    segy::fkFilterPanel(dipping2, 4000.0, band);
    CHECK(energy(flat2) / flatBefore < 0.05);
    // The planned (packed, cached-weight) path matches the direct one.
    {
        auto direct = panelWith(1.0 / 1300.0), planned = direct;
        segy::fkFilterPanel(direct, 4000.0, fk);
        const segy::FkFilterPlan plan = segy::makeFkFilterPlan(planned.size(), planned[0].size(), 4000.0, fk);
        segy::fkFilterPanel(planned, plan);
        double maxDiff = 0.0, peak = 0.0;
        for (size_t x = 0; x < direct.size(); ++x) {
            for (size_t i = 0; i < direct[x].size(); ++i) {
                maxDiff = std::max(maxDiff, double(std::fabs(direct[x][i] - planned[x][i])));
                peak = std::max(peak, double(std::fabs(direct[x][i])));
            }
        }
        CHECK(peak > 0.0 && maxDiff / peak < 1e-4);
    }
    CHECK(energy(dipping2) / dipBefore > 0.9);
    CHECK_NEAR(segy::fkFilterWeight(30.0, 30.0 / 1000.0, band), 1.0, 1e-12);
    CHECK_NEAR(segy::fkFilterWeight(30.0, 30.0 / 600.0, band), 0.0, 1e-12); // below 800 x 0.8
}

void testHorizons() {
    section("Horizons: snap to event, seabed auto-pick with outlier repair, point-to-point picks, flatten");
    const double pi = 3.14159265358979323846;
    auto ricker = [pi](double t, double f) {
        const double a = pi * f * t;
        return (1.0 - 2.0 * a * a) * std::exp(-a * a);
    };
    // A parabola peaking at 10.3: snapToEvent finds it to within 0.05.
    std::vector<float> p(21);
    for (int i = 0; i < 21; ++i) p[size_t(i)] = float(1.0 - 0.01 * (i - 10.3) * (i - 10.3));
    CHECK_NEAR(segy::snapToEvent(p.data(), 21, 8.0, 4, segy::PickMode::Peak), 10.3, 0.05);
    std::vector<float> z = {-2, -1, 1, 2, 3};
    CHECK_NEAR(segy::snapToEvent(z.data(), 5, 1.0, 2, segy::PickMode::ZeroCrossing), 1.5, 1e-9);

    // Seabed: 60 traces x 400 samples (4 ms), strong 25 Hz event at
    // 100 + 0.5 t samples, weaker events below, a little noise; trace 30
    // has a big noise burst above the seabed that must be repaired.
    const int traces = 60, samples = 400;
    const double dt = 0.004;
    std::mt19937 rng(7);
    std::normal_distribution<double> g(0.0, 0.01);
    std::vector<std::vector<float>> data(traces, std::vector<float>(samples));
    auto seabed = [](int t) { return 100.0 + 0.5 * t; };
    for (int t = 0; t < traces; ++t) {
        for (int i = 0; i < samples; ++i) {
            double v = ricker((i - seabed(t)) * dt, 25.0) + 0.2 * ricker((i - seabed(t) - 60) * dt, 25.0) + g(rng);
            data[size_t(t)][size_t(i)] = float(v);
        }
    }
    for (int i = 40; i < 44; ++i) data[30][size_t(i)] = 1.5f;
    // The last 5 traces are nearly empty (tiny noise only): no pick there.
    for (int tr = 55; tr < traces; ++tr) {
        for (int i = 0; i < samples; ++i) data[size_t(tr)][size_t(i)] = float(g(rng) * 0.1);
    }
    auto fetch = [&data, samples](int64_t idx, float* out) { std::copy_n(data[size_t(idx)].begin(), samples, out); };
    std::vector<double> picks = segy::autoPickSeabed(fetch, 0, traces, samples, 0.3, segy::PickMode::Peak);
    double worst = 0.0;
    for (int t = 0; t < 55; ++t) worst = std::max(worst, std::fabs(picks[size_t(t)] - seabed(t)));
    CHECK(worst < 1.0);
    bool emptyUnpicked = true;
    for (int t = 55; t < traces; ++t) emptyUnpicked = emptyUnpicked && std::isnan(picks[size_t(t)]);
    CHECK(emptyUnpicked);

    // A fading seabed at the edge: 150 traces, traces 120-139 have a seabed
    // too weak for the threshold (a deeper reflector is picked first), the
    // last 10 are empty. The weak run is re-tracked from the good stretch.
    {
        const int edgeTraces = 150;
        std::normal_distribution<double> quiet(0.0, 0.002);
        std::vector<std::vector<float>> edge(edgeTraces, std::vector<float>(samples));
        auto bed = [](int t) { return 80.0 + 0.5 * t; };
        for (int t = 0; t < edgeTraces; ++t) {
            const double strength = t >= 120 ? 0.15 : 1.0, deeper = t >= 120 ? 0.8 : 0.2;
            for (int i = 0; i < samples; ++i) {
                const double v = t >= 140 ? quiet(rng) * 0.1
                                          : strength * ricker((i - bed(t)) * dt, 25.0) +
                                                deeper * ricker((i - bed(t) - 60) * dt, 25.0) + quiet(rng);
                edge[size_t(t)][size_t(i)] = float(v);
            }
        }
        auto edgeFetch = [&edge, samples](int64_t idx, float* out) {
            std::copy_n(edge[size_t(idx)].begin(), samples, out);
        };
        std::vector<double> edgePicks =
            segy::autoPickSeabed(edgeFetch, 0, edgeTraces, samples, 0.3, segy::PickMode::Peak);
        double edgeWorst = 0.0;
        for (int t = 0; t < 140; ++t) edgeWorst = std::max(edgeWorst, std::fabs(edgePicks[size_t(t)] - bed(t)));
        CHECK(edgeWorst < 1.0);
        CHECK(std::isnan(edgePicks[145]));
        // A seabed muted away (deeper data remain) ends the horizon.
        for (int t = 120; t < 140; ++t) {
            for (int i = 0; i < samples; ++i) {
                edge[size_t(t)][size_t(i)] = float(0.3 * ricker((i - bed(t) - 60) * dt, 25.0) +
                                                   (i < bed(t) + 30 ? 0.0 : quiet(rng)));
            }
        }
        edgePicks = segy::autoPickSeabed(edgeFetch, 0, edgeTraces, samples, 0.3, segy::PickMode::Peak);
        bool mutedUnpicked = true;
        for (int t = 121; t < 140; ++t) mutedUnpicked = mutedUnpicked && std::isnan(edgePicks[size_t(t)]);
        CHECK(mutedUnpicked);
        CHECK(std::fabs(edgePicks[100] - bed(100)) < 1.0);
    }

    // Gap filling: linear inside, constant at the ends, all-NaN stays NaN.
    {
        const double nan = std::numeric_limits<double>::quiet_NaN();
        std::vector<double> filled = segy::fillHorizonGaps({nan, 10.0, nan, nan, 16.0, nan});
        CHECK_NEAR(filled[0], 10.0, 1e-12);
        CHECK_NEAR(filled[2], 12.0, 1e-12);
        CHECK_NEAR(filled[3], 14.0, 1e-12);
        CHECK_NEAR(filled[5], 16.0, 1e-12);
        CHECK(std::isnan(segy::fillHorizonGaps({nan, nan})[1]));
    }

    // Point to point on a curved event: anchors at traces 0 and 40.
    auto curve = [](int t) { return 150.0 + 8.0 * std::sin(t / 8.0); };
    for (int t = 0; t < traces; ++t) {
        for (int i = 0; i < samples; ++i) data[size_t(t)][size_t(i)] = float(ricker((i - curve(t)) * dt, 25.0) + g(rng));
    }
    std::vector<double> tracked = segy::pickBetween(fetch, samples, 0, curve(0), 40, curve(40), 10, 20, 0.7,
                                                    segy::PickMode::Peak);
    CHECK(tracked.size() == 41);
    worst = 0.0;
    for (int t = 0; t <= 40; ++t) worst = std::max(worst, std::fabs(tracked[size_t(t)] - curve(t)));
    CHECK(worst < 1.0);
    // Trust above any correlation: every in-between pick stays on the line.
    std::vector<double> line = segy::pickBetween(fetch, samples, 0, curve(0), 40, curve(40), 10, 20, 1.01,
                                                 segy::PickMode::Peak);
    bool onLine = true;
    for (int t = 1; t < 40; ++t) {
        const double expected = curve(0) + (curve(40) - curve(0)) * t / 40.0;
        onLine = onLine && std::fabs(line[size_t(t)] - expected) < 1e-9;
    }
    CHECK(onLine);
    // Backwards (B before A) works the same.
    std::vector<double> backwards = segy::pickBetween(fetch, samples, 40, curve(40), 0, curve(0), 10, 20, 0.7,
                                                      segy::PickMode::Peak);
    CHECK(backwards.size() == 41);
    CHECK_NEAR(backwards[40], curve(0), 1.0);

    // Flatten: a spike at 50 moved to 30.
    std::vector<float> spike(100, 0.0f);
    spike[50] = 1.0f;
    segy::flattenTrace(spike, 50.0, 30.0);
    CHECK_NEAR(spike[30], 1.0, 1e-6);
    CHECK_NEAR(spike[50], 0.0, 1e-6);
}

void testNormalizedAutocorrelation() {
    section("Analysis: normalized autocorrelation -- hand-computed values, spike, dead trace, lag clamp, periodicity");
    // x = 1,2,3,4: r0 = 30, r1 = 1*2+2*3+3*4 = 20, r2 = 1*3+2*4 = 11, r3 = 1*4 = 4.
    const float x[] = {1.0f, 2.0f, 3.0f, 4.0f};
    std::vector<float> r = segy::normalizedAutocorrelation(x, 4, 10); // lag clamped to n-1 = 3
    CHECK(r.size() == 4);
    CHECK_NEAR(r[0], 1.0, 1e-7);
    CHECK_NEAR(r[1], 20.0 / 30.0, 1e-7);
    CHECK_NEAR(r[2], 11.0 / 30.0, 1e-7);
    CHECK_NEAR(r[3], 4.0 / 30.0, 1e-7);

    // A single spike correlates only with itself: 1 at lag 0, 0 elsewhere.
    std::vector<float> spike(50, 0.0f);
    spike[20] = -3.0f;
    r = segy::normalizedAutocorrelation(spike.data(), 50, 10);
    CHECK_NEAR(r[0], 1.0, 1e-7);
    bool restZero = true;
    for (size_t k = 1; k < r.size(); ++k) restZero = restZero && r[k] == 0.0f;
    CHECK(restZero);

    // Dead trace: all zeros, no NaN.
    std::vector<float> dead(30, 0.0f);
    r = segy::normalizedAutocorrelation(dead.data(), 30, 5);
    bool allZero = std::all_of(r.begin(), r.end(), [](float v) { return v == 0.0f; });
    CHECK(allZero);

    // A sine with a 20-sample period peaks again at lag 20 (biased estimate:
    // (n - 20) / n of lag 0) and dips to about -(n - 10) / n at lag 10.
    const int n = 400;
    std::vector<float> sine(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) sine[size_t(i)] = float(std::sin(2.0 * 3.14159265358979323846 * i / 20.0));
    r = segy::normalizedAutocorrelation(sine.data(), n, 40);
    CHECK_NEAR(r[20], double(n - 20) / n, 0.01);
    CHECK_NEAR(r[10], -double(n - 10) / n, 0.01);
    bool bounded = std::all_of(r.begin(), r.end(), [](float v) { return std::fabs(v) <= 1.0f + 1e-6f; });
    CHECK(bounded);
}

void testWriteSegyFileRoundTrips() {
    section("Writer: writeSegyFile round-trips through the normal read path exactly");
    std::filesystem::path path = std::filesystem::temp_directory_path() / "segyread_test_writer_roundtrip.sgy";

    segy::BinaryHeader binHeader;
    binHeader.samplesPerTrace = 8;
    binHeader.sampleIntervalUs = 2000;
    binHeader.formatCode = segy::kIbmFloat32; // deliberately "wrong" -- writeSegyFile must force IEEE float32
    binHeader.tracesPerEnsemble = 1;
    binHeader.segyRevision = 1;

    std::vector<segy::WriteTrace> traces(3);
    for (int t = 0; t < 3; ++t) {
        traces[size_t(t)].headerBytes.assign(segy::kTraceHeaderSize, 0);
        segy::writeI32BE(traces[size_t(t)].headerBytes.data(), t + 1); // traceSequenceLine, bytes 1-4
        traces[size_t(t)].samples.resize(8);
        for (int s = 0; s < 8; ++s) traces[size_t(t)].samples[size_t(s)] = float(t * 10 + s) * 0.5f;
    }

    std::string error;
    std::string textHeader = "C 1 TEST HEADER LINE ONE\nC 2 SECOND LINE";
    bool ok = segy::writeSegyFile(path, textHeader, binHeader, traces, &error);
    CHECK(ok);

    segy::MappedFile file;
    CHECK(file.open(path));
    if (file.isOpen()) {
        segy::BinaryHeader readBack = segy::parseBinaryHeader(file.data() + segy::kTextHeaderSize);
        CHECK(readBack.formatCode == segy::kIeeeFloat32);
        CHECK(readBack.samplesPerTrace == 8);
        CHECK(readBack.sampleIntervalUs == 2000);
        CHECK(readBack.segyRevision == 1);

        std::string decodedText = segy::decodeEbcdicText(file.data());
        CHECK(decodedText.compare(0, 24, "C 1 TEST HEADER LINE ONE") == 0);

        size_t traceStride = segy::kTraceHeaderSize + 8 * sizeof(float);
        for (int t = 0; t < 3; ++t) {
            const uint8_t* traceBase = file.data() + segy::kHeaderTotalSize + size_t(t) * traceStride;
            segy::TraceHeader th = segy::parseTraceHeader(traceBase);
            CHECK(th.traceSequenceLine == t + 1);
            std::vector<float> decoded(8);
            segy::decodeSamples(traceBase + segy::kTraceHeaderSize, decoded.data(), 8, segy::kIeeeFloat32);
            for (int s = 0; s < 8; ++s) CHECK_NEAR(decoded[size_t(s)], float(t * 10 + s) * 0.5f, 1e-5f);
        }
    }
    file.close();

    // Chunked writing gives the same bytes, for chunk sizes that do and do
    // not divide the trace count (10 traces in chunks of 3, 5 and 64).
    std::vector<segy::WriteTrace> many(10);
    for (int t = 0; t < 10; ++t) {
        many[size_t(t)].headerBytes.assign(segy::kTraceHeaderSize, uint8_t(t));
        many[size_t(t)].samples.resize(8);
        for (int s = 0; s < 8; ++s) many[size_t(t)].samples[size_t(s)] = float(t * 100 + s);
    }
    auto readAll = [](const std::filesystem::path& p) {
        std::ifstream in(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    CHECK(segy::writeSegyFile(path, textHeader, binHeader, many, &error));
    const std::string whole = readAll(path);
    for (int64_t chunk : {3, 5, 64}) {
        std::filesystem::path chunkedPath = std::filesystem::temp_directory_path() / "segyread_test_writer_chunked.sgy";
        const bool chunkedOk = segy::writeSegyFileChunked(
            chunkedPath, textHeader, binHeader, 10,
            [&](int64_t begin, int64_t end, std::vector<segy::WriteTrace>& out) {
                for (int64_t t = begin; t < end; ++t) out[size_t(t - begin)] = many[size_t(t)];
            },
            &error, chunk);
        CHECK(chunkedOk);
        CHECK(readAll(chunkedPath) == whole);
        std::filesystem::remove(chunkedPath);
    }
    std::filesystem::remove(path);
}

} // namespace

// Header fields at chosen positions, mapping templates, text-header
// positions, trace selection and the rev 2 layout (header_fields.h).
static void testHeaderFields() {
    uint8_t h[240] = {};
    segy::writeI32BE(h + 20, 1234);          // CDP at 21
    segy::writeI16BE(h + 70, -100);          // scalar
    h[100] = 0x34; h[101] = 0x12;            // 0x1234 little-endian at 101
    const float f = 12.5f;
    uint32_t bits; std::memcpy(&bits, &f, 4);
    segy::writeU32BE(h + 200, bits);         // IEEE at 201
    segy::writeU32BE(h + 204, 0x42640000u);  // IBM 100.0 at 205
    segy::writeU16BE(h + 210, 65535);        // unsigned at 211
    CHECK_NEAR(segy::decodeField(h, {21, segy::FieldType::Int32, true}), 1234.0, 0.0);
    CHECK_NEAR(segy::decodeField(h, {71, segy::FieldType::Int16, true}), -100.0, 0.0);
    CHECK_NEAR(segy::decodeField(h, {101, segy::FieldType::Int16, false}), 4660.0, 0.0);
    CHECK_NEAR(segy::decodeField(h, {201, segy::FieldType::Ieee32, true}), 12.5, 0.0);
    CHECK_NEAR(segy::decodeField(h, {205, segy::FieldType::Ibm32, true}), 100.0, 1e-6);
    CHECK_NEAR(segy::decodeField(h, {211, segy::FieldType::UInt16, true}), 65535.0, 0.0);
    CHECK_NEAR(segy::decodeField(h, {211, segy::FieldType::Int16, true}), -1.0, 0.0);
    CHECK(std::isnan(segy::decodeField(h, {239, segy::FieldType::Int32, true})));

    // Template round trip, and a moved field normalised to its standard byte.
    segy::HeaderMapping m = segy::standardHeaderMapping();
    CHECK(m.isStandard());
    m.find("CDP")->spec = {201, segy::FieldType::Ieee32, true};
    CHECK(!m.isStandard());
    segy::HeaderMapping back;
    std::string err;
    CHECK(segy::headerMappingFromText(segy::headerMappingToText(m), back, &err));
    CHECK(back.find("CDP")->spec.firstByte == 201 && back.find("CDP")->spec.type == segy::FieldType::Ieee32);
    CHECK(!segy::headerMappingFromText("CDP = 239 4I BE\n", back, &err));
    uint8_t out[240];
    segy::normalizeTraceHeader(h, out, m);
    CHECK(segy::readI32BE(out + 20) == 13); // 12.5 rounded at byte 21
    // Float coordinates: x100 with scalar -100.
    segy::HeaderMapping mc = segy::standardHeaderMapping();
    mc.find("CDP_X")->spec = {201, segy::FieldType::Ieee32, true};
    segy::normalizeTraceHeader(h, out, mc);
    CHECK(segy::readI32BE(out + 180) == 1250 && segy::readI16BE(out + 70) == -100);

    // Text header positions, four notations; values and ranges ignored.
    std::string text(3200, ' ');
    auto put = [&text](int line, const std::string& s) { text.replace(size_t(line) * 80, s.size(), s); };
    put(0, "C 1 CDP_X 181-184 4I | XLINE 193-196 4I |");
    put(1, "C 2 INLINE :BYTES 13-16 XLINE :BYTES 17-20");
    put(2, "C 3 SRC. LINE ID(197-200); DET. LINE ID(233-236);");
    put(3, "C 4 BYTES 1-4=IL, BYTES 73-76 = CDP X");
    put(4, "C 5 FOLD: 10-13   IL RANGE : 6504 -25432");
    const std::vector<segy::FoundField> found = segy::findHeaderPositions(text);
    auto has = [&found](const char* key, int byte) {
        for (const segy::FoundField& f : found) if (f.key == key && f.firstByte == byte) return true;
        return false;
    };
    CHECK(has("CDP_X", 181));
    CHECK(has("XLINE", 193));
    CHECK(has("INLINE", 13));
    CHECK(has("XLINE", 17));
    CHECK(has("INLINE", 1));
    CHECK(has("CDP_X", 73));
    bool fold = false;
    for (const segy::FoundField& ff : found) fold = fold || ff.name.find("FOLD") != std::string::npos || ff.firstByte == 6504;
    CHECK(!fold);
    segy::HeaderMapping applied = segy::standardHeaderMapping();
    CHECK(segy::applyFoundFields(found, applied) > 0);

    // Selection: range, every Nth, key range with a step.
    segy::TraceSelection sel;
    sel.first = 10; sel.last = 30; sel.every = 5;
    CHECK(segy::traceSelected(sel, 15, h, m) && !segy::traceSelected(sel, 16, h, m) && !segy::traceSelected(sel, 35, h, m));
    segy::TraceSelection keySel;
    keySel.ranges.push_back({"CDP", 1000, 2000, 2});
    const segy::HeaderMapping std = segy::standardHeaderMapping();
    CHECK(segy::traceSelected(keySel, 0, h, std)); // 1234: in range, even step from 1000
    keySel.ranges[0].step = 5;
    CHECK(!segy::traceSelected(keySel, 0, h, std));

    // Layout: rev 2 with two extended text headers.
    std::vector<uint8_t> file(3600 + 2 * 3200 + 240 + 400, 0x40);
    std::memset(file.data() + 3200, 0, 400);
    file[3500] = 2; file[3501] = 0;
    segy::writeI16BE(file.data() + 3504, 2);
    segy::SegyLayout layout = segy::analyseLayout(file.data(), file.size());
    CHECK(layout.layoutSupported && layout.dataStart == 3600 + 6400 && layout.extendedText.size() == 2);
    // Rev 1: a first-trace offset is ignored with a note.
    file[3500] = 1;
    segy::writeI16BE(file.data() + 3504, 0);
    segy::writeU32BE(file.data() + 3524, 5000);
    layout = segy::analyseLayout(file.data(), file.size());
    CHECK(layout.dataStart == 3600 && !layout.notes.empty());
    // Rev 2 offset beyond the file: headers only, with a reason.
    file[3500] = 2;
    segy::writeU32BE(file.data() + 3524, 999999);
    layout = segy::analyseLayout(file.data(), file.size());
    CHECK(!layout.layoutSupported && !layout.reason.empty());
}

// Print page model: template text round trip, layout inside the page and
// fit to page, text-header title fields (print_layout.h).
static void testPrintLayout() {
    segy::PrintTemplate t = segy::defaultPrintTemplate();
    t.paper = segy::PaperSize::Letter;
    t.landscape = false;
    t.format = "PNG";
    t.find("title")->fontPt = 18;
    t.find("colorbar")->visible = false;
    t.find("axes")->color = 0x123456;
    segy::PrintTemplate back;
    std::string err;
    CHECK(segy::printTemplateFromText(segy::printTemplateToText(t), back, &err));
    CHECK(back.paper == segy::PaperSize::Letter && !back.landscape && back.format == "PNG");
    CHECK_NEAR(back.find("title")->fontPt, 18.0, 1e-9);
    CHECK(!back.find("colorbar")->visible && back.find("axes")->color == 0x123456u);
    CHECK(!segy::printTemplateFromText("paper A4\n", back, &err));

    double w = 0, h = 0;
    segy::paperSizeMm(segy::PaperSize::A4, true, &w, &h);
    CHECK_NEAR(w, 297.0, 1e-9);
    CHECK_NEAR(h, 210.0, 1e-9);

    const segy::PrintTemplate d = segy::defaultPrintTemplate();
    const segy::PrintLayout L = segy::layoutPrintPage(d, 3);
    auto inside = [&](const segy::RectMm& r) {
        return !r.valid() || (r.x >= L.content.x - 1e-9 && r.y >= L.content.y - 1e-9 &&
                              r.right() <= L.content.right() + 1e-9 && r.bottom() <= L.content.bottom() + 1e-9);
    };
    for (const segy::RectMm* r : {&L.title, &L.timeAxis, &L.traceAxis, &L.seismic, &L.colorbar, &L.history, &L.footer}) {
        CHECK(inside(*r));
    }
    CHECK(L.seismic.valid() && L.title.bottom() <= L.traceAxis.y + 1e-9 && L.seismic.bottom() <= L.history.y + 1e-9);
    CHECK(L.history.right() <= L.footer.x + 1e-9);
    CHECK(L.colorbar.x >= L.seismic.right());
    // Fit to page: hidden elements give their room to the seismic.
    segy::PrintTemplate bare = d;
    for (segy::PrintElement& e : bare.elements) e.visible = false;
    const segy::PrintLayout B = segy::layoutPrintPage(bare, 3);
    CHECK_NEAR(B.seismic.w, B.content.w, 1e-9);
    CHECK_NEAR(B.seismic.h, B.content.h, 1e-9);

    // Title fields only from labelled values.
    std::string text(3200, ' ');
    auto put = [&text](int line, const std::string& s) { text.replace(size_t(line) * 80, s.size(), s); };
    put(0, "C 1 CLIENT: Shockwave Energy      JOB: 123");
    put(1, "C 2 SURVEY = Paragon 2D");
    put(2, "C 3 LINE: 1630   AREA: North Sea");
    put(3, "C 4 THE LINE WAS SHOT IN 2019");
    segy::TextHeaderFields f = segy::extractTextHeaderFields(text);
    CHECK(f.client == "Shockwave Energy");
    CHECK(f.survey == "Paragon 2D");
    CHECK(f.line == "1630");
    std::string empty(3200, ' ');
    put(0, "C 1 CLIENT:                              JOB:                     LINE:");
    f = segy::extractTextHeaderFields(text.substr(0, 80) + empty.substr(80));
    CHECK(f.client.empty() && f.line.empty());
}

#ifdef SEGY_HAVE_ZGY
// ZGY volume (zgy_volume.h): a cube written here with OpenZGY, 70 x 90 x
// 100 (crossing the 64-sample bricks), value 10000 i + 100 j + k at index
// (i, j, k); inline numbers 100, 102, ..., crosslines 500, 501, ...
static void testSurveyMap() {
    // A rotated 3D survey: inlines 100..140 step 2, crosslines 1000..1199,
    // bins 25 m (inline spacing) x 12.5 m (crossline spacing), the inline
    // direction (increasing crossline) at azimuth 30 degrees.
    const double az = 30.0 * 3.14159265358979323846 / 180.0;
    auto xyOf = [&](double il, double xl, double* x, double* y) {
        const double u = (xl - 1000.0) * 12.5, v = (il - 100.0) / 2.0 * 25.0;
        *x = 500000.0 + u * std::sin(az) + v * std::cos(az);
        *y = 6000000.0 + u * std::cos(az) - v * std::sin(az);
    };
    std::vector<segy::SurveyPoint> pts;
    for (int il = 100; il <= 140; il += 2) {
        for (int xl = 1000; xl < 1200; ++xl) {
            segy::SurveyPoint p;
            p.inl = il;
            p.xl = xl;
            xyOf(il, xl, &p.x, &p.y);
            pts.push_back(p);
            if (il == 120 && xl == 1100) pts.push_back(p); // fold 2 at one position
        }
    }
    segy::SurveyMap m = segy::buildSurveyMap(pts, true);
    CHECK(m.is3D && !m.swapped);
    CHECK(m.inlineMin == 100 && m.inlineMax == 140 && m.inlineStep == 2 && m.inlineCount == 21);
    CHECK(m.crosslineMin == 1000 && m.crosslineMax == 1199 && m.crosslineStep == 1 && m.crosslineCount == 200);
    CHECK(m.na == 21 && m.nb == 200 && m.maxFold == 2 && m.occupiedCells == 21 * 200);
    CHECK(m.expectedPositions == 21 * 200 && m.occupiedPositions == 21 * 200);
    CHECK(m.hasXY && m.misfitRms < 1e-6);
    CHECK_NEAR(m.inlineSpacing, 25.0, 1e-6);
    CHECK_NEAR(m.crosslineSpacing, 12.5, 1e-6);
    CHECK_NEAR(m.inlineAzimuth, 30.0, 1e-6);
    CHECK_NEAR(m.inlineLength, 199 * 12.5, 1e-6);
    double x = 0, y = 0, ex = 0, ey = 0;
    xyOf(140, 1199, &ex, &ey);
    CHECK_NEAR(m.corners[2].x, ex, 1e-4);
    CHECK_NEAR(m.corners[2].y, ey, 1e-4);
    m.worldXY(120, 1050, &x, &y);
    double il = 0, xl = 0;
    m.lineAt(x, y, &il, &xl);
    CHECK_NEAR(il, 120.0, 1e-6);
    CHECK_NEAR(xl, 1050.0, 1e-6);

    // Binned: at most 64 cells per axis.
    segy::SurveyMap b = segy::buildSurveyMap(pts, true, 64);
    CHECK(b.nb <= 64 && b.cellCrosslines == 4 && b.na == 21);

    // Roles read the other way round (the "inline" field holds the short
    // lines): the longest lines become the inlines.
    std::vector<segy::SurveyPoint> swappedPts = pts;
    for (segy::SurveyPoint& p : swappedPts) std::swap(p.inl, p.xl);
    segy::SurveyMap s = segy::buildSurveyMap(swappedPts, true);
    CHECK(s.is3D && s.swapped && s.inlineMin == 100 && s.crosslineMax == 1199);
    CHECK_NEAR(s.inlineAzimuth, 30.0, 1e-6);
    segy::SurveyMap ns = segy::buildSurveyMap(swappedPts, false);
    CHECK(!ns.swapped && ns.inlineMin == 1000);

    // Without coordinates: still 3D from the line numbers.
    std::vector<segy::SurveyPoint> noXy = pts;
    for (segy::SurveyPoint& p : noXy) p.x = p.y = 0.0;
    segy::SurveyMap n = segy::buildSurveyMap(noXy, true);
    CHECK(n.is3D && !n.hasXY && !n.swapped);

    // 2D: one inline number; both numbers counting together; X/Y on a line.
    std::vector<segy::SurveyPoint> line;
    for (int k = 0; k < 500; ++k) {
        segy::SurveyPoint p;
        p.inl = 1630;
        p.xl = 4000 + k;
        p.x = 1000.0 + 12.5 * k;
        p.y = 2000.0 + 6.0 * k;
        line.push_back(p);
    }
    CHECK(!segy::buildSurveyMap(line, true).is3D);
    for (segy::SurveyPoint& p : line) p.inl = p.xl + 7;
    CHECK(!segy::buildSurveyMap(line, true).is3D);
    for (size_t k = 0; k < line.size(); ++k) {
        line[k].inl = double(1 + k % 5);
        line[k].xl = double(100 + k / 5);
    }
    segy::SurveyMap flat = segy::buildSurveyMap(line, true);
    CHECK(!flat.is3D && flat.reason.find("X/Y") != std::string::npos);
    CHECK(!segy::buildSurveyMap({}, true).is3D);
}

static void testZgyVolume() {
    const int64_t ni = 70, nj = 90, nk = 100;
    auto value = [](int64_t i, int64_t j, int64_t k) { return float(10000 * i + 100 * j + k); };
    const std::string path = (std::filesystem::temp_directory_path() / "segytest_cube.zgy").string();
    {
        OpenZGY::ZgyWriterArgs args;
        args.filename(path)
            .size(ni, nj, nk)
            .datatype(OpenZGY::SampleDataType::float32)
            .ilstart(100).ilinc(2).xlstart(500).xlinc(1)
            .zstart(0).zinc(4)
            .zunit(OpenZGY::UnitDimension::time, "ms", 0.001)
            .corners({{{1000.0, 2000.0}, {1000.0 + 25.0 * (ni - 1), 2000.0}, {1000.0, 2000.0 + 12.5 * (nj - 1)},
                       {1000.0 + 25.0 * (ni - 1), 2000.0 + 12.5 * (nj - 1)}}});
        auto w = OpenZGY::IZgyWriter::open(args);
        std::vector<float> all(static_cast<size_t>(ni * nj * nk));
        for (int64_t i = 0; i < ni; ++i)
            for (int64_t j = 0; j < nj; ++j)
                for (int64_t k = 0; k < nk; ++k) all[size_t((i * nj + j) * nk + k)] = value(i, j, k);
        w->write({0, 0, 0}, {ni, nj, nk}, all.data());
        w->finalize();
        w->close();
    }
    std::string err;
    auto v = segy::ZgyVolume::open(path, &err);
    CHECK(v != nullptr);
    if (!v) return;
    const segy::ZgyInfo& in = v->info();
    CHECK(in.inlines == ni && in.crosslines == nj && in.samples == nk);
    CHECK(v->traceCount() == ni * nj && v->samplesPerTrace() == int(nk));
    CHECK_NEAR(v->inlineNumber(3), 106.0, 1e-9);
    CHECK_NEAR(v->crosslineNumber(5), 505.0, 1e-9);
    CHECK(in.domain == segy::ZgyInfo::Domain::Time && in.zUnit == "ms");
    CHECK_NEAR(in.zStep, 4.0, 1e-9);
    CHECK(in.sampleType == "float32" && in.levels > 1);
    double x = 0, y = 0;
    v->worldXY(ni - 1, nj - 1, &x, &y);
    CHECK_NEAR(x, 1000.0 + 25.0 * (ni - 1), 1e-6);
    CHECK_NEAR(y, 2000.0 + 12.5 * (nj - 1), 1e-6);

    // Traces in inline order: first, centre, last, and a part of one.
    std::vector<float> tr(static_cast<size_t>(nk));
    bool ok = true;
    for (int64_t t : {int64_t(0), (ni / 2) * nj + nj / 2, ni * nj - 1}) {
        v->read(t, 0, int(nk), tr.data());
        for (int64_t k = 0; k < nk; ++k) ok = ok && tr[size_t(k)] == value(t / nj, t % nj, k);
    }
    CHECK(ok);
    v->read(65 * nj + 70, 60, 10, tr.data()); // across the brick edge at 64
    ok = true;
    for (int k = 0; k < 10; ++k) ok = ok && tr[size_t(k)] == value(65, 70, 60 + k);
    CHECK(ok);

    // Sections: orientation and values.
    std::vector<float> sec;
    CHECK(v->readInline(65, sec, &err) && sec.size() == size_t(nj * nk));
    CHECK(sec[size_t(70 * nk + 3)] == value(65, 70, 3));
    CHECK(v->readCrossline(80, sec, &err) && sec.size() == size_t(ni * nk));
    CHECK(sec[size_t(66 * nk + 99)] == value(66, 80, 99));
    CHECK(v->readSlice(70, sec, &err) && sec.size() == size_t(ni * nj));
    CHECK(sec[size_t(69 * nj + 89)] == value(69, 89, 70));

    // Bounds: controlled errors, no data.
    CHECK(!v->readInline(ni, sec, &err) && !err.empty());
    CHECK(!v->readCrossline(-1, sec, &err));
    CHECK(!v->readSlice(nk, sec, &err));
    v->read(ni * nj, 0, int(nk), tr.data());
    CHECK(tr[0] == 0.0f && tr[size_t(nk - 1)] == 0.0f);

    // A coarser level: every sample filled, within the data's range.
    v->read(10 * nj + 10, 0, int(nk), tr.data(), 1);
    ok = true;
    for (float s : tr) ok = ok && s >= 0.0f && s <= value(ni - 1, nj - 1, nk - 1);
    CHECK(ok);

    // A tiny cache still reads correctly (bricks are re-read).
    v->setCacheBudget(1);
    v->read(0, 0, int(nk), tr.data());
    CHECK(tr[size_t(nk - 1)] == value(0, 0, nk - 1));

    // Errors that reach the UI as messages.
    CHECK(segy::ZgyVolume::open(path + ".missing", &err) == nullptr && err.find("Unable to open ZGY file") != std::string::npos);
    const std::string junk = (std::filesystem::temp_directory_path() / "segytest_junk.zgy").string();
    {
        std::ofstream(junk) << "not a zgy file";
    }
    CHECK(segy::ZgyVolume::open(junk, &err) == nullptr);
    v.reset();
    std::filesystem::remove(path);
    std::filesystem::remove(junk);
}
#endif

int main() {
    std::printf("SEG-Y native rewrite -- test harness\n");
    std::printf("AVX2 available: %s\n\n", segy::cpuSupportsAvx2() ? "yes" : "no");

    testIbmFloatKnownValues();
    testIbmFloatRoundTripViaEncoder();
    testAvx2MatchesScalar();
    testHeaderParsing();
    testHeaderFields();
    testPrintLayout();
    testSurveyMap();
#ifdef SEGY_HAVE_ZGY
    testZgyVolume();
#endif
    testEbcdicDecode();
    testEbcdicDecodeDetectsAlreadyAsciiHeader();
    testDecodeSamplesAllFormats();
    testPyramidFinestLevel(false);
    testPyramidFinestLevel(true);
    testPyramidCoarseLevelsExact();
    testEmptyAndDegenerateInputs();
    testSelectScanTraceHeadersMatchesParseTraceHeader();
    testSelectTracesFiltersByRangeAndIncrement();
    testSortTraceIndicesMultiKeyStable();
    testPyramidTraceIndexMapMatchesDirectSubsetBuild();
    testAxisTicksBasicContract();
    testColorScalesEndpointsAndZero();
    testChromeTickCountNeverExceedsMax();
    testChromeOverlapAvoidance();
    testChromeTimeUnitSelection();
    testChromeColorBarPolarity();
    testChromeSettingsToggleOffMargins();
    testWiggleTraceCountBounded();
    testWiggleEnvelopePointCountBounded();
    testWiggleNoEnvelopeGivesOnePointPerSample();
    testWigglePointsWithinPlotBounds();
    testWiggleEnvelopeMatchesBruteForceMinMax();
    testHistogramBinsMatchKnownDistribution();
    testHistogramClampsOutOfRangeValues();
    testSpectrumPeaksAtKnownFrequency();
    testBandpassFilterIsolatesPassband();
    testWriteSegyFileRoundTrips();
    testNormalizedAutocorrelation();
    testSigcorHelpers();
    testSigcorAgainstReference();
    testSigcorEstimates();
    testXfSpectrum();
    testFk();
    testTraceDerivative();
    testTraceHeaderDefinitions();
    testCrossCorrelationAndSidePeak();
    testHorizons();
    testDepthConversion();
    testProcessing();
    testEffectiveClip();
    testMutes();
    testBandpassShapes();
    testPhaseScan();
    testSosFiltFiltMatchesScipy();
    testSosFiltFiltPaddingTypesMatchScipy();
    testDesignButterworthBand();
    testButterworthCornerGain();
    testGainCurveInterpolation();
    testAgcEqualizesAmplitude();
    testAgcIsViewIndependent();
    testAgcClipReplacesRawAndManualClip();

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures;
}
