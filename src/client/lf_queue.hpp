#pragma once
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <memory>
#include <new>
#include <span>
#include <utility>
#include <vector>

enum class Permissions { Read, Write, Shared };

template <Permissions P>
concept IsReader = P == Permissions::Read;

template <Permissions P>
concept IsWriter = P == Permissions::Write;

template <Permissions P>
concept IsShared = P == Permissions::Shared;

// shared
// capacity rounds up to a power of two; positions are monotonic counters
// masked into the buffer, so full and empty never alias and every slot is
// usable
template <typename T, size_t c_size> struct lf_queue_storage {
  explicit lf_queue_storage(size_t capacity)
      : data(std::bit_ceil(capacity)), mask(data.size() - 1), read_pos(0),
        read_pos_cached(0), write_pos(0), write_pos_cached(0) {}

  std::vector<T> data;
  size_t mask;

  alignas(c_size) std::atomic<size_t> read_pos;
  alignas(c_size) size_t read_pos_cached;

  alignas(c_size) std::atomic<size_t> write_pos;
  alignas(c_size) size_t write_pos_cached;
};

template <typename T, Permissions P = Permissions::Shared,
          size_t c_size = std::hardware_destructive_interference_size>
class lf_queue {
public:
  using storage_t = lf_queue_storage<T, c_size>;

  // Shared constructor (owns storage)
  explicit lf_queue(size_t capacity)
    requires IsShared<P>
      : m_storage(std::make_shared<storage_t>(capacity)) {}

  // Internal constructor for views
  explicit lf_queue(std::shared_ptr<storage_t> storage)
      : m_storage(std::move(storage)) {}

  // Move ctor (important for performance-sensitive code)
  lf_queue(lf_queue &&other) noexcept = default;
  lf_queue &operator=(lf_queue &&other) noexcept = default;

  // Move-only: copying a view would create a second producer or consumer
  // racing on the non-atomic cached positions
  lf_queue(const lf_queue &) = delete;
  lf_queue &operator=(const lf_queue &) = delete;

  auto push(T &&item) -> bool
    requires(not IsReader<P>)
  {
    auto &s = *m_storage;

    const auto curr = s.write_pos.load(std::memory_order_relaxed);

    if (curr - s.read_pos_cached == s.data.size()) {
      s.read_pos_cached = s.read_pos.load(std::memory_order_acquire);
      if (curr - s.read_pos_cached == s.data.size())
        return false;
    }

    s.data[curr & s.mask] = std::forward<T>(item);
    s.write_pos.store(curr + 1, std::memory_order_release);
    return true;
  }

  // Moves up to items.size() into the ring, returns how many fit; one
  // release store publishes the whole batch. Never blocks, partial at full
  auto push_batch(std::span<T> items) -> size_t
    requires(not IsReader<P>)
  {
    auto &s = *m_storage;

    const auto curr = s.write_pos.load(std::memory_order_relaxed);

    auto free_slots = s.data.size() - (curr - s.read_pos_cached);
    if (free_slots < items.size()) {
      s.read_pos_cached = s.read_pos.load(std::memory_order_acquire);
      free_slots = s.data.size() - (curr - s.read_pos_cached);
    }

    const auto n = std::min(free_slots, items.size());
    for (auto i = 0uz; i < n; ++i) {
      s.data[(curr + i) & s.mask] = std::move(items[i]);
    }
    if (n != 0) {
      s.write_pos.store(curr + n, std::memory_order_release);
    }
    return n;
  }

  auto pop(T &item) -> bool
    requires(not IsWriter<P>)
  {
    auto &s = *m_storage;

    const auto curr = s.read_pos.load(std::memory_order_relaxed);

    if (curr == s.write_pos_cached) {
      s.write_pos_cached = s.write_pos.load(std::memory_order_acquire);
      if (curr == s.write_pos_cached)
        return false;
    }

    item = std::move(s.data[curr & s.mask]);
    s.read_pos.store(curr + 1, std::memory_order_release);
    return true;
  }

  // Moves up to out.size() out of the ring, returns how many were there;
  // one release store frees the whole batch. Never blocks, partial at empty
  auto pop_batch(std::span<T> out) -> size_t
    requires(not IsWriter<P>)
  {
    auto &s = *m_storage;

    const auto curr = s.read_pos.load(std::memory_order_relaxed);

    auto available = s.write_pos_cached - curr;
    if (available < out.size()) {
      s.write_pos_cached = s.write_pos.load(std::memory_order_acquire);
      available = s.write_pos_cached - curr;
    }

    const auto n = std::min(available, out.size());
    for (auto i = 0uz; i < n; ++i) {
      out[i] = std::move(s.data[(curr + i) & s.mask]);
    }
    if (n != 0) {
      s.read_pos.store(curr + n, std::memory_order_release);
    }
    return n;
  }

  // One-shot: consumes the shared queue and hands out the single writer
  // and single reader, so SPSC holds by construction
  auto split() &&
    requires IsShared<P>
  {
    auto storage = std::move(m_storage);
    return std::pair{lf_queue<T, Permissions::Write, c_size>{storage},
                     lf_queue<T, Permissions::Read, c_size>{storage}};
  }

  auto size() const noexcept -> size_t {
    auto &s = *m_storage;

    // read first: positions are monotonic and write >= read always, so
    // loading read before write can only overestimate, never underflow
    const auto r = s.read_pos.load(std::memory_order_acquire);
    const auto w = s.write_pos.load(std::memory_order_acquire);

    const auto n = w - r;
    return n <= s.data.size() ? n : s.data.size();
  }

  auto getCapacity() const noexcept -> size_t { return m_storage->data.size(); }

private:
  std::shared_ptr<storage_t> m_storage;
};
