#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

// exact percentiles over recorded samples, sorted once at report time
struct latency_histogram {
  auto record(uint64_t latency_ns) -> void { m_samples.push_back(latency_ns); }

  auto count() const noexcept -> uint64_t { return m_samples.size(); }

  // sorts samples in place; call once recording is done
  auto finalize() -> void {
    std::sort(m_samples.begin(), m_samples.end());
  }

  auto percentile(double p) const -> uint64_t {
    if (m_samples.empty()) {
      return 0;
    }
    auto idx =
        static_cast<size_t>(p * static_cast<double>(m_samples.size() - 1));
    return m_samples[idx];
  }

  auto max() const -> uint64_t {
    return m_samples.empty() ? 0 : m_samples.back();
  }

  auto mean() const -> uint64_t {
    if (m_samples.empty()) {
      return 0;
    }
    auto sum = uint64_t{};
    for (auto sample : m_samples) {
      sum += sample;
    }
    return sum / m_samples.size();
  }

private:
  std::vector<uint64_t> m_samples;
};
