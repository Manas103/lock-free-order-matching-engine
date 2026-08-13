// Percentile reporting over a preallocated sample buffer.
//
// nth_element rather than a full sort: percentiles only need the k-th
// element in place, which is average O(n) per percentile instead of
// O(n log n) once. At a few million samples that is the difference between
// the reporting step being invisible and it being noticeable. Samples are
// reserved up front so the measurement loop itself never allocates.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace lfmatch {

class LatencySamples {
public:
    explicit LatencySamples(size_t reserve_n) { samples_.reserve(reserve_n); }

    void add(uint64_t ns) { samples_.push_back(ns); }
    size_t count() const { return samples_.size(); }
    bool empty() const { return samples_.empty(); }

    uint64_t percentile(double p) {
        if (samples_.empty()) return 0;
        size_t k = static_cast<size_t>(p * static_cast<double>(samples_.size() - 1));
        if (k >= samples_.size()) k = samples_.size() - 1;
        std::nth_element(samples_.begin(), samples_.begin() + static_cast<long>(k),
                         samples_.end());
        return samples_[k];
    }

    uint64_t max_value() const {
        uint64_t m = 0;
        for (uint64_t v : samples_) m = v > m ? v : m;
        return m;
    }

    double mean() const {
        if (samples_.empty()) return 0.0;
        long double s = 0;
        for (uint64_t v : samples_) s += static_cast<long double>(v);
        return static_cast<double>(s / static_cast<long double>(samples_.size()));
    }

    void print(const std::string& label) {
        std::printf("%-28s n=%-10zu mean=%8.0f ns  p50=%6llu  p90=%6llu  p99=%7llu  p99.9=%8llu  max=%9llu\n",
                    label.c_str(), samples_.size(), mean(),
                    static_cast<unsigned long long>(percentile(0.50)),
                    static_cast<unsigned long long>(percentile(0.90)),
                    static_cast<unsigned long long>(percentile(0.99)),
                    static_cast<unsigned long long>(percentile(0.999)),
                    static_cast<unsigned long long>(max_value()));
    }

private:
    std::vector<uint64_t> samples_;
};

}  // namespace lfmatch
