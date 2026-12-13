#pragma once
#include "common/types.hpp"
#include "latency.hpp"
#include "lf_queue.hpp"
#include <chrono>
#include <iostream>
#include <memory>
#include <print>
#include <ratio>
#include <stop_token>
#include <thread>

template <typename T>
concept DurationLike =
    requires(T t) { std::chrono::duration_cast<std::chrono::nanoseconds>(t); };

template <DurationLike Duration> struct consumer {
  using lf_queue_read = lf_queue<MarketUpdate, Permissions::Read>;

public:
  consumer(lf_queue_read queue, Duration &&delay_per_update,
           bool bench = false)
      : m_queue(std::move(queue)),
        m_delay_per_update(std::forward<Duration>(delay_per_update)),
        m_bench(bench) {}

  auto start_consuming() -> void {
    if (m_bench) {
      m_bench_start = std::chrono::steady_clock::now();
    }

    m_consuming_thread = std::make_unique<std::jthread>(
        [token = m_stop_source.get_token(), queue = std::move(m_queue),
         sum = &sum,
         delay = m_delay_per_update, bench = m_bench, hist = &m_histogram,
         dropped = &m_dropped, last_seq = &m_last_seq]() mutable {
          auto market_update = MarketUpdate{};

          while (not token.stop_requested() || (bench && queue.size() != 0)) {
            if (bench) {
              if (queue.pop(market_update)) {
                // end-to-end: send stamp to pop time, includes queue dwell
                auto recv_ns = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count());
                auto latency =
                    recv_ns >= market_update.send_timestamp_ns
                        ? recv_ns - market_update.send_timestamp_ns
                        : 0;
                hist->record(latency);
                if (*last_seq != 0 &&
                    market_update.seq != *last_seq + 1) {
                  *dropped += market_update.seq - *last_seq - 1;
                }
                *last_seq = market_update.seq;
              }
              continue;
            }
            queue.pop(market_update);
            // do some stuff with this
            *sum += market_update.price;
            auto target = std::chrono::steady_clock::now() + delay;

            while (std::chrono::steady_clock::now() < target) {
              // busy wait (or _mm_pause on x86)
            }
            static auto counter = 0;
            counter++;
            // if (counter % 500 == 0) {
            std::print("\r{:010.2f} Queue Size: {:<5}", *sum, queue.size());
            std::cout << std::flush;
            // };
          }
        });
  }

  auto stop_consuming() noexcept -> void {
    m_stop_source.request_stop();
    m_consuming_thread->join();
  }

  // no-op unless constructed with bench = true; call after stop_consuming
  auto report_bench() -> void {
    if (not m_bench) {
      return;
    }
    m_histogram.finalize();
    auto elapsed_s = std::chrono::duration<double>(
                         std::chrono::steady_clock::now() - m_bench_start)
                         .count();
    auto count = m_histogram.count();
    auto total = count + m_dropped;
    std::println("bench: {} msgs in {:.2f}s ({:.0f} msgs/sec)", count,
                 elapsed_s, elapsed_s > 0 ? count / elapsed_s : 0);
    std::println("bench: latency ns p50 {} p99 {} max {} mean {}",
                 m_histogram.percentile(0.5), m_histogram.percentile(0.99),
                 m_histogram.max(), m_histogram.mean());
    std::println("bench: {} dropped ({:.4f}%)", m_dropped,
                 total == 0 ? 0.0
                            : 100.0 * static_cast<double>(m_dropped) /
                                  static_cast<double>(total));
  }

private:
  void wait_hybrid() const {
    auto target = std::chrono::steady_clock::now() + m_delay_per_update;

    if (m_delay_per_update > std::chrono::microseconds(50)) {
      std::this_thread::sleep_for(m_delay_per_update -
                                  std::chrono::microseconds(50));
    }

    while (std::chrono::steady_clock::now() < target) {
    }
  }
  lf_queue_read m_queue;
  Duration m_delay_per_update;
  std::stop_source m_stop_source;
  std::unique_ptr<std::jthread> m_consuming_thread;
  bool m_bench;
  latency_histogram m_histogram;
  uint64_t m_last_seq = 0;
  uint64_t m_dropped = 0;
  std::chrono::steady_clock::time_point m_bench_start;

  double sum;
};
