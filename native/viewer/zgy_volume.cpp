#include "zgy_volume.h"

#include "api.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>

namespace segy {

namespace {
constexpr int64_t kBrick = 64;

int64_t sizeAtLod(int64_t n, int lod) { return (n + (int64_t(1) << lod) - 1) >> lod; }
} // namespace

std::shared_ptr<ZgyVolume> ZgyVolume::open(const std::string& path, std::string* error) {
    std::shared_ptr<ZgyVolume> v(new ZgyVolume());
    try {
        v->reader_ = OpenZGY::IZgyReader::open(path);
        const auto& r = *v->reader_;
        const auto n = r.size();
        ZgyInfo& i = v->info_;
        i.inlines = n[0];
        i.crosslines = n[1];
        i.samples = n[2];
        i.inlineStart = r.annotstart()[0];
        i.inlineStep = r.annotinc()[0];
        i.crosslineStart = r.annotstart()[1];
        i.crosslineStep = r.annotinc()[1];
        i.zStart = r.zstart();
        i.zStep = r.zinc();
        i.zUnit = r.zunitname();
        i.zToSI = r.zunitfactor();
        switch (r.zunitdim()) {
        case OpenZGY::UnitDimension::time: i.domain = ZgyInfo::Domain::Time; break;
        case OpenZGY::UnitDimension::length: i.domain = ZgyInfo::Domain::Depth; break;
        default: i.domain = ZgyInfo::Domain::Unknown; break;
        }
        switch (r.datatype()) {
        case OpenZGY::SampleDataType::int8: i.sampleType = "int8"; break;
        case OpenZGY::SampleDataType::int16: i.sampleType = "int16"; break;
        case OpenZGY::SampleDataType::float32: i.sampleType = "float32"; break;
        default: i.sampleType = "unknown"; break;
        }
        i.rangeLow = r.datarange()[0];
        i.rangeHigh = r.datarange()[1];
        const auto c = r.corners();
        for (int k = 0; k < 4; ++k) i.corners[size_t(k)] = {c[size_t(k)][0], c[size_t(k)][1]};
        i.levels = std::max(1, int(r.nlods()));
        if (i.inlines <= 0 || i.crosslines <= 0 || i.samples <= 0) throw std::runtime_error("the file holds no samples");
        if (r.bricksize()[0] != kBrick || r.bricksize()[1] != kBrick || r.bricksize()[2] != kBrick) {
            throw std::runtime_error("unsupported brick size (only 64 x 64 x 64)");
        }
    } catch (const std::exception& e) {
        if (error) *error = std::string("Unable to open ZGY file:\n") + path + "\nOpenZGY reported: " + e.what();
        return nullptr;
    }
    return v;
}

ZgyVolume::~ZgyVolume() {
    try {
        if (reader_) reader_->close();
    } catch (...) {
    }
}

void ZgyVolume::worldXY(int64_t i, int64_t j, double* x, double* y) const {
    // Corners: (0,0), (last il, 0), (0, last xl); the grid is regular.
    const double fi = info_.inlines > 1 ? double(i) / double(info_.inlines - 1) : 0.0;
    const double fj = info_.crosslines > 1 ? double(j) / double(info_.crosslines - 1) : 0.0;
    const auto& c = info_.corners;
    *x = c[0][0] + (c[1][0] - c[0][0]) * fi + (c[2][0] - c[0][0]) * fj;
    *y = c[0][1] + (c[1][1] - c[0][1]) * fi + (c[2][1] - c[0][1]) * fj;
}

void ZgyVolume::setCacheBudget(size_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    budget_ = bytes;
}

int64_t ZgyVolume::bricksRead() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return bricksRead_;
}

std::shared_ptr<const ZgyVolume::Column> ZgyVolume::column(int lod, int64_t bi, int64_t bj) const {
    const Key key{lod, bi, bj};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = cache_.find(key);
        if (it != cache_.end()) {
            lru_.splice(lru_.begin(), lru_, it->second.second);
            return it->second.first;
        }
    }
    // Read outside the lock: other threads keep using the cache meanwhile
    // (two threads may read the same column once; harmless). The size may
    // run into the padding up to the next brick: OpenZGY allows that.
    auto c = std::make_shared<Column>();
    const int64_t nk = sizeAtLod(info_.samples, lod);
    c->samples = (nk + kBrick - 1) / kBrick * kBrick;
    c->data.assign(size_t(kBrick * kBrick * c->samples), 0.0f);
    reader_->read({bi * kBrick, bj * kBrick, 0}, {kBrick, kBrick, c->samples}, c->data.data(), lod);
    const size_t bytes = c->data.size() * sizeof(float);
    std::lock_guard<std::mutex> lock(mutex_);
    ++bricksRead_;
    auto it = cache_.find(key);
    if (it != cache_.end()) return it->second.first;
    lru_.push_front(key);
    cache_.emplace(key, std::make_pair(c, lru_.begin()));
    cachedBytes_ += bytes;
    // At least 8 columns stay, whatever the budget (enough for the workers
    // of a pyramid build walking columns in order).
    while (cachedBytes_ > budget_ && cache_.size() > 8) {
        auto victim = cache_.find(lru_.back());
        cachedBytes_ -= victim->second.first->data.size() * sizeof(float);
        cache_.erase(victim);
        lru_.pop_back();
    }
    return c;
}

void ZgyVolume::read(int64_t trace, int s0, int count, float* out, int lod) const {
    if (count <= 0) return;
    const int64_t nj = info_.crosslines;
    if (trace < 0 || trace >= traceCount()) {
        std::fill(out, out + count, 0.0f);
        return;
    }
    const int L = std::clamp(lod, 0, info_.levels - 1);
    const int64_t il = (trace / nj) >> L, xl = (trace % nj) >> L;
    const int64_t nkL = sizeAtLod(info_.samples, L);
    const std::shared_ptr<const Column> c = column(L, il / kBrick, xl / kBrick);
    const float* t = c->data.data() + size_t(((il % kBrick) * kBrick + (xl % kBrick)) * c->samples);
    for (int s = 0; s < count; ++s) {
        const int64_t k = std::min<int64_t>(int64_t(s0 + s) >> L, nkL - 1);
        out[s] = k < 0 ? 0.0f : t[k];
    }
}

bool ZgyVolume::readSubvolume(const std::array<int64_t, 3>& start, const std::array<int64_t, 3>& size, float* out,
                              std::string* error) const {
    const int64_t n[3] = {info_.inlines, info_.crosslines, info_.samples};
    for (int a = 0; a < 3; ++a) {
        if (start[size_t(a)] < 0 || size[size_t(a)] <= 0 || start[size_t(a)] + size[size_t(a)] > n[a]) {
            static const char* names[3] = {"inline", "crossline", "sample"};
            if (error) *error = std::string("Out of range ") + names[a] + " request";
            return false;
        }
    }
    try {
        reader_->read({start[0], start[1], start[2]}, {size[0], size[1], size[2]}, out, 0);
    } catch (const std::exception& e) {
        if (error) *error = std::string("ZGY read failed: ") + e.what();
        return false;
    }
    return true;
}

bool ZgyVolume::readInline(int64_t i, std::vector<float>& out, std::string* error) const {
    out.assign(size_t(info_.crosslines * info_.samples), 0.0f);
    return readSubvolume({i, 0, 0}, {1, info_.crosslines, info_.samples}, out.data(), error);
}

bool ZgyVolume::readCrossline(int64_t j, std::vector<float>& out, std::string* error) const {
    out.assign(size_t(info_.inlines * info_.samples), 0.0f);
    return readSubvolume({0, j, 0}, {info_.inlines, 1, info_.samples}, out.data(), error);
}

bool ZgyVolume::readSlice(int64_t k, std::vector<float>& out, std::string* error) const {
    out.assign(size_t(info_.inlines * info_.crosslines), 0.0f);
    return readSubvolume({0, 0, k}, {info_.inlines, info_.crosslines, 1}, out.data(), error);
}

} // namespace segy
