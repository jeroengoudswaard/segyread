// View > Survey Map (COPILOT 73): for 3D data, a map of the inline and
// crossline ranges -- the fold per (inline, crossline) cell drawn in X/Y,
// the outline through the four corners with their line numbers and
// coordinates, and the traces on screen in orange. Opens by itself when a
// file that reads as 3D is opened; 2D data is just loaded. SEG-Y and ZGY
// share it: the points come from the trace headers (fields chosen here) or
// from the ZGY geometry, the map itself from survey_map.h.
#pragma once

#include "survey_map.h"
#include "viewer_qt.h"

#include <QWidget>

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

class QCheckBox;
class QComboBox;
class QLabel;
class QPushButton;

namespace segyqt {

// Which header fields give the lines and the positions (SEG-Y; a ZGY
// volume has its own geometry and ignores these).
struct SurveyFields {
    std::string inlineKey = "INLINE"; // a segy::standardHeaderMapping() key
    std::string crosslineKey = "XLINE";
    std::string xyPair = "CDP"; // "CDP", "SOU", "REC", or "" for none
    bool autoSwap = true;       // the longest lines are the inlines (the first, automatic read only)
    bool operator==(const SurveyFields& o) const {
        return inlineKey == o.inlineKey && crosslineKey == o.crosslineKey && xyPair == o.xyPair &&
               autoSwap == o.autoSwap;
    }
    bool operator!=(const SurveyFields& o) const { return !(*this == o); }
};

// One point per trace of `ds`, or -- `sampleCount` > 0 -- of that many
// traces spread pseudo-randomly over the file (the quick check on open).
// Safe on a worker thread: reads the mapped file or the ZGY geometry only.
// `done` (optional) counts traces read.
std::vector<segy::SurveyPoint> surveyPointsOf(const Dataset& ds, const SurveyFields& fields, int64_t sampleCount,
                                              std::atomic<int64_t>* done = nullptr);

class SurveyMapChart;

class SurveyMapWindow : public QWidget {
public:
    explicit SurveyMapWindow(QWidget* parent = nullptr);

    // A new map for `dataset`, read with `fields`.
    void setResult(std::shared_ptr<Dataset> dataset, const SurveyFields& fields, const segy::SurveyMap& map,
                   std::shared_ptr<const std::vector<segy::SurveyPoint>> points);
    void setScanning(const QString& text); // empty: done
    const Dataset* dataset() const { return dataset_.get(); }
    std::shared_ptr<Dataset> datasetPtr() const { return dataset_; }
    SurveyFields fields() const;
    // The traces on screen [t0, t1) of this dataset, drawn in orange (t1 <= t0: none).
    void setViewTraces(int64_t t0, int64_t t1);
    // A field choice changed: read the map again with these fields.
    void setFieldsChangedCallback(std::function<void(const SurveyFields&)> callback) { onFieldsChanged_ = std::move(callback); }

private:
    std::shared_ptr<Dataset> dataset_;
    QWidget* fieldsRow_ = nullptr;
    QComboBox* inlineCombo_ = nullptr;
    QComboBox* crosslineCombo_ = nullptr;
    QComboBox* xyCombo_ = nullptr;
    SurveyMapChart* chart_ = nullptr;
    QLabel* infoLabel_ = nullptr;
    QLabel* hoverLabel_ = nullptr;
    std::function<void(const SurveyFields&)> onFieldsChanged_;
    bool syncing_ = false;

    void selectFields(const SurveyFields& fields);
};

} // namespace segyqt
