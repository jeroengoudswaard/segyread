// Survey map (COPILOT 73): is the loaded data a 3D survey, and if so, which
// inline and crossline ranges does it cover and where. Built from one
// (inline, crossline, X, Y) point per trace -- read from the trace headers
// for SEG-Y, from the volume's geometry for ZGY -- so the same code serves
// both. 2D data (one line number varies, or the X/Y positions lie on one
// line) is just loaded; 3D data gets the map.
//
// After Ewoud's segy_reader geometry scan: a fold grid per (inline,
// crossline) cell, binned to at most `maxCells` per axis, the four corners
// and their X/Y. The outline is drawn in X/Y through an affine fit of
// (inline, crossline) -> (X, Y), so its orientation follows the coordinates
// the user chose. Qt-free; tested in segytest (testSurveyMap).
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace segy {

struct SurveyPoint {
    double inl = 0.0, xl = 0.0; // line numbers as read
    double x = 0.0, y = 0.0;    // world coordinates (scalar applied); 0,0 = none
};

struct SurveyCorner {
    double inl = 0.0, xl = 0.0, x = 0.0, y = 0.0;
};

struct SurveyMap {
    bool is3D = false;
    std::string reason; // one line: why 2D or 3D ("one inline", "X/Y on a line", ...)
    int64_t traces = 0;

    // Line ranges after any swap (see `swapped`), with their step: the
    // greatest common divisor of the differences between line numbers.
    int64_t inlineMin = 0, inlineMax = 0, inlineStep = 1, inlineCount = 0; // distinct values
    int64_t crosslineMin = 0, crosslineMax = 0, crosslineStep = 1, crosslineCount = 0;
    // True when the fields' roles were swapped because the lines read as
    // "inline" were the shorter ones (the longest lines are the inlines).
    bool swapped = false;

    // Fold grid: cells (a = inline, b = crossline), each `cellInlines` x
    // `cellCrosslines` lines; fold[a * nb + b] traces.
    int na = 0, nb = 0;
    int64_t cellInlines = 1, cellCrosslines = 1;
    std::vector<int32_t> fold;
    int32_t maxFold = 0;
    int64_t occupiedCells = 0;
    int64_t expectedPositions = 0; // inline positions x crossline positions (at the step)
    int64_t occupiedPositions = 0; // distinct (inline, crossline) pairs with a trace

    // X/Y: x = c[0] + c[1] * inl + c[2] * xl, y = c[3] + c[4] * inl + c[5] * xl
    // (least squares over all traces with coordinates).
    bool hasXY = false;
    std::array<double, 6> affine{};
    double misfitRms = 0.0; // m, of the fit
    // (min il, min xl), (max il, min xl), (max il, max xl), (min il, max xl).
    std::array<SurveyCorner, 4> corners{};
    double inlineLength = 0.0;    // along one inline (crossline direction), in m (or lines without X/Y)
    double crosslineLength = 0.0; // along one crossline
    double inlineSpacing = 0.0;   // m between neighbouring inlines (at the step); 0 without X/Y
    double crosslineSpacing = 0.0;
    double inlineAzimuth = 0.0;   // degrees from north (Y) of the inline direction (increasing crossline)

    // X/Y of an (inline, crossline) position (needs hasXY).
    void worldXY(double inl, double xl, double* x, double* y) const;
    // The nearest (inline, crossline) to a world position (needs hasXY).
    void lineAt(double x, double y, double* inl, double* xl) const;
};

// Builds the map from every trace's point. `autoSwap`: make the longest
// lines the inlines (swap the fields' roles when they read the other way).
SurveyMap buildSurveyMap(const std::vector<SurveyPoint>& points, bool autoSwap, int maxCells = 1024);

} // namespace segy
