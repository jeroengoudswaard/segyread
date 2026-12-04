#include "survey_map.h"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace segy {

namespace {

constexpr double kPi = 3.14159265358979323846;

struct LineStats {
    int64_t min = 0, max = 0, step = 1, count = 0;
};

// Range, distinct count and step (gcd of the differences) of line numbers.
LineStats lineStats(std::vector<int64_t> values) {
    LineStats s;
    if (values.empty()) return s;
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
    s.min = values.front();
    s.max = values.back();
    s.count = int64_t(values.size());
    int64_t g = 0;
    for (size_t k = 1; k < values.size(); ++k) g = std::gcd(g, values[k] - values[k - 1]);
    s.step = g > 0 ? g : 1;
    return s;
}

// Solves the 3x3 system m * r = v (Gaussian elimination with pivoting).
bool solve3(std::array<std::array<double, 3>, 3> m, std::array<double, 3> v, std::array<double, 3>& r) {
    for (int c = 0; c < 3; ++c) {
        int p = c;
        for (int k = c + 1; k < 3; ++k) {
            if (std::fabs(m[size_t(k)][size_t(c)]) > std::fabs(m[size_t(p)][size_t(c)])) p = k;
        }
        if (std::fabs(m[size_t(p)][size_t(c)]) < 1e-12) return false;
        std::swap(m[size_t(c)], m[size_t(p)]);
        std::swap(v[size_t(c)], v[size_t(p)]);
        for (int k = c + 1; k < 3; ++k) {
            const double f = m[size_t(k)][size_t(c)] / m[size_t(c)][size_t(c)];
            for (int j = c; j < 3; ++j) m[size_t(k)][size_t(j)] -= f * m[size_t(c)][size_t(j)];
            v[size_t(k)] -= f * v[size_t(c)];
        }
    }
    for (int c = 2; c >= 0; --c) {
        double sum = v[size_t(c)];
        for (int j = c + 1; j < 3; ++j) sum -= m[size_t(c)][size_t(j)] * r[size_t(j)];
        r[size_t(c)] = sum / m[size_t(c)][size_t(c)];
    }
    return true;
}

bool hasPosition(const SurveyPoint& p) { return p.x != 0.0 || p.y != 0.0; }

// Least-squares (inline, crossline) -> (X, Y) over the points with a
// position; false when there are too few or they don't span a plane.
bool fitAffine(const std::vector<SurveyPoint>& points, std::array<double, 6>& c, double* rms) {
    double mi = 0.0, mx = 0.0;
    int64_t n = 0;
    for (const SurveyPoint& p : points) {
        if (!hasPosition(p)) continue;
        mi += p.inl;
        mx += p.xl;
        ++n;
    }
    if (n < 3) return false;
    mi /= double(n);
    mx /= double(n);
    std::array<std::array<double, 3>, 3> m{};
    std::array<double, 3> vx{}, vy{};
    for (const SurveyPoint& p : points) {
        if (!hasPosition(p)) continue;
        const double row[3] = {1.0, p.inl - mi, p.xl - mx};
        for (int a = 0; a < 3; ++a) {
            for (int b = 0; b < 3; ++b) m[size_t(a)][size_t(b)] += row[a] * row[b];
            vx[size_t(a)] += row[a] * p.x;
            vy[size_t(a)] += row[a] * p.y;
        }
    }
    std::array<double, 3> rx{}, ry{};
    if (!solve3(m, vx, rx) || !solve3(m, vy, ry)) return false;
    c = {rx[0] - rx[1] * mi - rx[2] * mx, rx[1], rx[2], ry[0] - ry[1] * mi - ry[2] * mx, ry[1], ry[2]};
    double sum = 0.0;
    for (const SurveyPoint& p : points) {
        if (!hasPosition(p)) continue;
        const double ex = c[0] + c[1] * p.inl + c[2] * p.xl - p.x;
        const double ey = c[3] + c[4] * p.inl + c[5] * p.xl - p.y;
        sum += ex * ex + ey * ey;
    }
    *rms = std::sqrt(sum / double(n));
    return true;
}

// Ratio of the minor to the major spread of the positions (0: on a line).
double xyFlatness(const std::vector<SurveyPoint>& points) {
    double sx = 0.0, sy = 0.0;
    int64_t n = 0;
    for (const SurveyPoint& p : points) {
        if (!hasPosition(p)) continue;
        sx += p.x;
        sy += p.y;
        ++n;
    }
    if (n < 3) return -1.0;
    sx /= double(n);
    sy /= double(n);
    double cxx = 0.0, cyy = 0.0, cxy = 0.0;
    for (const SurveyPoint& p : points) {
        if (!hasPosition(p)) continue;
        cxx += (p.x - sx) * (p.x - sx);
        cyy += (p.y - sy) * (p.y - sy);
        cxy += (p.x - sx) * (p.y - sy);
    }
    const double tr = cxx + cyy, det = cxx * cyy - cxy * cxy;
    const double disc = std::sqrt(std::max(0.0, tr * tr / 4.0 - det));
    const double major = tr / 2.0 + disc, minor = std::max(0.0, tr / 2.0 - disc);
    return major > 0.0 ? std::sqrt(minor / major) : -1.0;
}

} // namespace

void SurveyMap::worldXY(double inl, double xl, double* x, double* y) const {
    *x = affine[0] + affine[1] * inl + affine[2] * xl;
    *y = affine[3] + affine[4] * inl + affine[5] * xl;
}

void SurveyMap::lineAt(double x, double y, double* inl, double* xl) const {
    const double det = affine[1] * affine[5] - affine[2] * affine[4];
    if (std::fabs(det) < 1e-12) {
        *inl = *xl = 0.0;
        return;
    }
    const double dx = x - affine[0], dy = y - affine[3];
    *inl = (dx * affine[5] - dy * affine[2]) / det;
    *xl = (affine[1] * dy - affine[4] * dx) / det;
}

SurveyMap buildSurveyMap(const std::vector<SurveyPoint>& input, bool autoSwap, int maxCells) {
    SurveyMap m;
    m.traces = int64_t(input.size());
    if (input.size() < 4) {
        m.reason = "too few traces for a survey";
        return m;
    }
    std::vector<SurveyPoint> points = input;
    auto statsOf = [&points](bool inlines) {
        std::vector<int64_t> v;
        v.reserve(points.size());
        for (const SurveyPoint& p : points) v.push_back(std::llround(inlines ? p.inl : p.xl));
        return lineStats(std::move(v));
    };
    LineStats il = statsOf(true), xl = statsOf(false);
    m.hasXY = fitAffine(points, m.affine, &m.misfitRms);

    // The longest lines are the inlines: an inline runs along the crosslines.
    auto lengths = [&](double* inlineLen, double* crosslineLen) {
        if (m.hasXY) {
            *inlineLen = double(xl.max - xl.min) * std::hypot(m.affine[2], m.affine[5]);
            *crosslineLen = double(il.max - il.min) * std::hypot(m.affine[1], m.affine[4]);
        } else {
            *inlineLen = double((xl.max - xl.min) / xl.step + 1);
            *crosslineLen = double((il.max - il.min) / il.step + 1);
        }
    };
    lengths(&m.inlineLength, &m.crosslineLength);
    if (autoSwap && il.count > 1 && xl.count > 1 && m.inlineLength < m.crosslineLength) {
        for (SurveyPoint& p : points) std::swap(p.inl, p.xl);
        std::swap(il, xl);
        std::swap(m.affine[1], m.affine[2]);
        std::swap(m.affine[4], m.affine[5]);
        std::swap(m.inlineLength, m.crosslineLength);
        m.swapped = true;
    }
    m.inlineMin = il.min;
    m.inlineMax = il.max;
    m.inlineStep = il.step;
    m.inlineCount = il.count;
    m.crosslineMin = xl.min;
    m.crosslineMax = xl.max;
    m.crosslineStep = xl.step;
    m.crosslineCount = xl.count;

    // Positions on the line grid, and the distinct ones holding a trace.
    const int64_t nIl = (il.max - il.min) / il.step + 1, nXl = (xl.max - xl.min) / xl.step + 1;
    m.expectedPositions = nIl * nXl;
    {
        std::vector<int64_t> keys;
        keys.reserve(points.size());
        for (const SurveyPoint& p : points) {
            const int64_t a = (std::llround(p.inl) - il.min) / il.step, b = (std::llround(p.xl) - xl.min) / xl.step;
            keys.push_back(a * nXl + b);
        }
        std::sort(keys.begin(), keys.end());
        m.occupiedPositions = int64_t(std::unique(keys.begin(), keys.end()) - keys.begin());
    }

    // 2D or 3D.
    const double flat = xyFlatness(points);
    if (il.count < 2) {
        m.reason = "one inline number";
    } else if (xl.count < 2) {
        m.reason = "one crossline number";
    } else if (m.occupiedPositions <= std::max(il.count, xl.count) + 1) {
        m.reason = "inline and crossline change together (a single line)";
    } else if (flat >= 0.0 && flat < 0.02) {
        m.reason = "the X/Y positions lie on one line";
    } else {
        m.is3D = true;
        m.reason = "inline and crossline both vary over an area";
    }
    if (!m.is3D) return m;

    // Fold grid, binned to at most maxCells per axis.
    maxCells = std::max(1, maxCells);
    m.cellInlines = (nIl + maxCells - 1) / maxCells;
    m.cellCrosslines = (nXl + maxCells - 1) / maxCells;
    m.na = int((nIl + m.cellInlines - 1) / m.cellInlines);
    m.nb = int((nXl + m.cellCrosslines - 1) / m.cellCrosslines);
    m.fold.assign(size_t(m.na) * size_t(m.nb), 0);
    for (const SurveyPoint& p : points) {
        const int64_t a = (std::llround(p.inl) - il.min) / il.step / m.cellInlines;
        const int64_t b = (std::llround(p.xl) - xl.min) / xl.step / m.cellCrosslines;
        int32_t& f = m.fold[size_t(a) * size_t(m.nb) + size_t(b)];
        ++f;
        m.maxFold = std::max(m.maxFold, f);
    }
    for (int32_t f : m.fold) m.occupiedCells += f > 0 ? 1 : 0;

    const double i0 = double(il.min), i1 = double(il.max), x0 = double(xl.min), x1 = double(xl.max);
    const double cornerLines[4][2] = {{i0, x0}, {i1, x0}, {i1, x1}, {i0, x1}};
    for (int k = 0; k < 4; ++k) {
        SurveyCorner& c = m.corners[size_t(k)];
        c.inl = cornerLines[k][0];
        c.xl = cornerLines[k][1];
        if (m.hasXY) m.worldXY(c.inl, c.xl, &c.x, &c.y);
    }
    if (m.hasXY) {
        m.inlineSpacing = std::hypot(m.affine[1], m.affine[4]) * double(il.step);
        m.crosslineSpacing = std::hypot(m.affine[2], m.affine[5]) * double(xl.step);
        double az = std::atan2(m.affine[2], m.affine[5]) * 180.0 / kPi;
        if (az < 0.0) az += 360.0;
        m.inlineAzimuth = az;
    }
    return m;
}

} // namespace segy
