#pragma once
#include "common/qos.hpp"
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
  using lf_queue_read = lf_queue<stamped_update, Permissions::Read>;

public:
  consumer(lf_queue_read queue, Duration &&delay_per_update,
           bool bench = false)
      : m_queue(std::move(queue)),
        m_delay_per_update(std::forward<Duration>(delay_per_update)),
        m_bench(bench) {}

  // thread lambda captures member addresses, so the consumer cannot move
  consumer(const consumer &) = delete;
  consumer &operator=(const consumer &) = delete;
  consumer(consumer &&) = delete;
  consumer &operator=(consumer &&) = delete;

  ~consumer() { stop_consuming(); }

  auto start_consuming() -> void {
    if (m_bench) {
      m_bench_start = std::chrono::steady_clock::now();
    }

    m_consuming_thread = std::make_unique<std::jthread>(
        [queue = std::move(m_queue), sum = &sum,
         delay = m_delay_per_update, bench = m_bench, hist = &m_histogram,
         kernel_hist = &m_kernel_histogram, dwell_hist = &m_dwell_histogram,
         missing_stamps = &m_missing_stamps,
         clamped_stages = &m_clamped_stages,
         dropped = &m_dropped,
         last_seq = &m_last_seq](std::stop_token token) mutable {
          set_user_interactive_qos();
          auto stamped = stamped_update{};
          stamped_update batch[64];

          while (not token.stop_requested() || (bench && queue.size() != 0)) {
            if (bench) {
              // drain what's there in one batch; recv_ns is the batch pop
              // time, shared by its messages
              const auto n = queue.pop_batch(batch);
              // end-to-end: send stamp to pop time, includes queue dwell
              auto recv_ns = static_cast<uint64_t>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count());
              for (auto i = 0uz; i < n; ++i) {
                const auto &stamped = batch[i];
                const auto &market_update = stamped.update;
                auto latency =
                    recv_ns >= market_update.send_timestamp_ns
                        ? recv_ns - market_update.send_timestamp_ns
                        : 0;
                hist->record(latency);
                // stage split from the kernel stamp: send->kernel is wire
                // plus kernel queueing, kernel->pop is reader wakeup plus
                // SPSC dwell. Missing stamps and clock skew are counted,
                // not silently dropped or clamped, so the stage p50s
                // cannot flatter invisibly
                if (stamped.kernel_recv_ns == 0) {
                  (*missing_stamps)++;
                } else {
                  if (stamped.kernel_recv_ns <
                      market_update.send_timestamp_ns) {
                    (*clamped_stages)++;
                  }
                  kernel_hist->record(
                      stamped.kernel_recv_ns >=
                              market_update.send_timestamp_ns
                          ? stamped.kernel_recv_ns -
                                market_update.send_timestamp_ns
                          : 0);
                  if (recv_ns < stamped.kernel_recv_ns) {
                    (*clamped_stages)++;
                  }
                  dwell_hist->record(recv_ns >= stamped.kernel_recv_ns
                                         ? recv_ns - stamped.kernel_recv_ns
                                         : 0);
                }
                if (*last_seq != 0 &&
                    market_update.seq != *last_seq + 1) {
                  *dropped += market_update.seq - *last_seq - 1;
                }
                *last_seq = market_update.seq;
              }
              continue;
            }
            queue.pop(stamped);
            // do some stuff with this
            *sum += stamped.update.price;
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
    if (m_consuming_thread && m_consuming_thread->joinable()) {
      m_consuming_thread->request_stop();
      m_consuming_thread->join();
    }
  }

  // no-op unless constructed with bench = true; call after stop_consuming
  auto report_bench() -> void {
    if (not m_bench) {
      return;
    }
    m_histogram.finalize();
    m_kernel_histogram.finalize();
    m_dwell_histogram.finalize();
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
    if (m_kernel_histogram.count() != 0) {
      std::println("bench: send->kernel ns p50 {} p99 {}",
                   m_kernel_histogram.percentile(0.5),
                   m_kernel_histogram.percentile(0.99));
      std::println("bench: kernel->pop ns p50 {} p99 {}",
                   m_dwell_histogram.percentile(0.5),
                   m_dwell_histogram.percentile(0.99));
    }
    if (m_missing_stamps != 0 || m_clamped_stages != 0) {
      std::println("bench: {} missing kernel stamps, {} clamped stage "
                   "samples (clock skew)",
                   m_missing_stamps, m_clamped_stages);
    }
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
  std::unique_ptr<std::jthread> m_consuming_thread;
  bool m_bench;
  latency_histogram m_histogram;
  latency_histogram m_kernel_histogram;
  latency_histogram m_dwell_histogram;
  uint64_t m_missing_stamps = 0;
  uint64_t m_clamped_stages = 0;
  uint64_t m_last_seq = 0;
  uint64_t m_dropped = 0;
  std::chrono::steady_clock::time_point m_bench_start;

  double sum;
};
