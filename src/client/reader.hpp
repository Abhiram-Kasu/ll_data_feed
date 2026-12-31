#include "client/lf_queue.hpp"
#include "common/qos.hpp"
#include "common/types.hpp"
#include "network/udp_socket.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <optional>
#include <print>
#include <ranges>
#include <stop_token>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>

enum class ReaderState {
  Initialized,
  Reading,
};
struct diag_internal {
  std::atomic<uint64_t> num_received;
  std::atomic<uint64_t> num_dropped;
};
struct diag {
  uint64_t num_dropped, num_received;
};
template <ReaderState T> struct reader {
  using lf_queue_write = lf_queue<stamped_update, Permissions::Write>;
  template <ReaderState> friend struct reader;

private:
public:
  reader(reader<ReaderState::Initialized> &&other)
      : write_queue(std::move(other.write_queue)),
        socket(std::move(other.socket)),
        // socket was already moved into the thread, so this just moves the
        // empty shell
        diagnostics(std::move(other.diagnostics)),
        reading_thread(std::move(other.reading_thread)) {}

  reader(lf_queue_write write_queue, udp_socket<SocketType::Receiever> socket)
    requires(T == ReaderState::Initialized)
      : write_queue(std::move(write_queue)), socket(std::move(socket))

  {}

  auto start_reading(uint16_t port)
      -> std::expected<reader<ReaderState::Reading>, std::error_code>
    requires(T == ReaderState::Initialized)
  {

    // kernel receive stamps, so the bench can split send->kernel from
    // queue dwell instead of reporting one conflated number
    auto timestamp_option = 1;
    if (setsockopt(socket.native_handle(), SOL_SOCKET, SO_TIMESTAMP,
                   &timestamp_option, sizeof(timestamp_option)) == -1) {
      return std::unexpected(std::error_code(errno, std::system_category()));
    }

    // bind the udp socket
    auto res = socket.bind(port);
    if (not res.has_value()) {
      return std::unexpected(res.error());
    }

    std::println("Bound to port: {}", port);

    if (auto res = socket.join_multicast_group("239.255.0.1"); not res) {
      return std::unexpected(res.error());
    }

    std::println("Listening for packets");

    if (auto res = socket.set_nonblocking(); not res) {
      return std::unexpected(res.error());
    }

    // implement kqueue here
    auto kq = kqueue();
    if (kq == -1) {
      return std::unexpected(std::error_code(errno, std::system_category()));
    }

    // first we need to register the socket with kqueue to listen for read
    // events
    struct kevent event[2];
    EV_SET(&event[0], socket.native_handle(), EVFILT_READ,
           EV_ADD | EV_ENABLE | EV_CLEAR, 0, 0, nullptr);

    EV_SET(&event[1], WAKEUP_EVENT_ID, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0,
           nullptr);
    // apply changes to our kqueue
    if (kevent(kq, event, 2, NULL, 0, NULL) == -1) {
      auto ec = std::error_code(errno, std::system_category());
      close(kq);
      return std::unexpected(ec);
    }

    auto diagnostics_copy = auto(this->diagnostics);

    reading_thread = std::make_unique<std::jthread>(
        [socket = std::move(socket), kq, diagnostics_copy,
         write_queue_copy =
             std::move(write_queue)](const std::stop_token &stoken) mutable {
          set_user_interactive_qos();
          // setup callback for stopping; optional so it can be destroyed
          // before close(kq) below, since its destructor unregisters the
          // callback and waits out one already running
          auto wakeup = [kq]() {
            std::println("Sending Wakeup Event");
            struct kevent trigger_ev;
            EV_SET(&trigger_ev, WAKEUP_EVENT_ID, EVFILT_USER, 0, NOTE_TRIGGER,
                   0, nullptr);
            kevent(kq, &trigger_ev, 1, nullptr, 0, nullptr);
          };
          std::optional<std::stop_callback<decltype(wakeup)>> stop_cb;
          stop_cb.emplace(stoken, wakeup);

          struct kevent event_list[MAX_NUM_EVENTS];
          uint8_t buffer[sizeof(MarketUpdate)];

          auto last_counter_seen = 0z;

          for (;;) {

            if (stoken.stop_requested()) {
              std::println("ACK stop requested and breaking");
              break;
            }
            const auto num_events =
                kevent(kq, NULL, 0, event_list, MAX_NUM_EVENTS, NULL);
            if (num_events == -1) {
              if (errno == EINTR) {
                continue;
              }
              std::println(stderr, "kevent wait failed: {}",
                           std::strerror(errno));
              break;
            }

            for (auto &event :
                 std::span{event_list, static_cast<size_t>(num_events)}) {

              if (event.ident == WAKEUP_EVENT_ID) {
                // We were woken up by the stop_callback.
                // The loop will go back to the top, see stop_requested(), and
                // break.
                std::println("Received close request from kq");
                continue;
              } else if (event.ident == socket.native_handle()) {
                // packets still arrive one recvmsg at a time, but a drain
                // usually finds several queued; stage them and publish
                // with one release store per batch instead of per packet
                stamped_update batch[64];
                auto staged = 0uz;
                // diagnostics accumulate locally and publish once per
                // flush, not one atomic RMW per packet
                auto received = 0uz;
                auto dropped = 0uz;
                auto flush = [&] {
                  if (staged == 0) {
                    return;
                  }
                  auto pushed = write_queue_copy.push_batch(
                      std::span{batch, staged});
                  dropped += staged - pushed;
                  if (received != 0) {
                    diagnostics_copy->num_received.fetch_add(
                        received, std::memory_order_relaxed);
                    received = 0;
                  }
                  if (dropped != 0) {
                    diagnostics_copy->num_dropped.fetch_add(
                        dropped, std::memory_order_relaxed);
                    dropped = 0;
                  }
                  staged = 0;
                };
                for (;;) {
                  auto sender_addr = sockaddr_in{};
                  auto iov = iovec{buffer, sizeof(MarketUpdate)};
                  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(timeval))];
                  auto msg = msghdr{};
                  msg.msg_name = &sender_addr;
                  msg.msg_namelen = sizeof(sender_addr);
                  msg.msg_iov = &iov;
                  msg.msg_iovlen = 1;
                  msg.msg_control = control;
                  msg.msg_controllen = sizeof(control);

                  auto bytes_read =
                      recvmsg(socket.native_handle(), &msg, 0);

                  if (bytes_read > 0) {
                    const auto address = inet_ntoa(sender_addr.sin_addr);
                    const auto port = ntohs(sender_addr.sin_port);
                    // reinterpret as marketupdate
                    auto *market_update =
                        reinterpret_cast<MarketUpdate *>(&buffer);

                    auto kernel_recv_ns = uint64_t{0};
                    for (auto *cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr;
                         cmsg = CMSG_NXTHDR(&msg, cmsg)) {
                      if (cmsg->cmsg_level == SOL_SOCKET &&
                          cmsg->cmsg_type == SCM_TIMESTAMP) {
                        auto tv = timeval{};
                        std::memcpy(&tv, CMSG_DATA(cmsg), sizeof(tv));
                        kernel_recv_ns =
                            static_cast<uint64_t>(tv.tv_sec) * 1'000'000'000 +
                            static_cast<uint64_t>(tv.tv_usec) * 1'000;
                      }
                    }

                    if (market_update->seq != last_counter_seen + 1) {
                      ++dropped;
                    }
                    last_counter_seen = market_update->seq;

                    batch[staged++] =
                        stamped_update{*market_update, kernel_recv_ns};
                    ++received;
                    if (staged == std::size(batch)) {
                      flush();
                    }

                  } else {
                    if (bytes_read < 0 && errno != EAGAIN &&
                        errno != EWOULDBLOCK) {
                      if (errno == EINTR) {
                        continue;
                      }
                      std::println(stderr, "Failed to read");
                    }
                    break;
                  }
                }
                flush();
              }
            }
          }
          // destroy the callback before closing: after a self-exit, a
          // late stop_reading() must not trigger kevent on a closed fd
          stop_cb.reset();
          std::println("Closing kq");
          close(kq);
        });

    return static_cast<reader<ReaderState::Reading>>(std::move(*this));
  }

  [[nodiscard]] auto get_diag() const noexcept -> diag {
    return diag{diagnostics->num_dropped.load(std::memory_order_acquire),
                diagnostics->num_received.load(std::memory_order_acquire)};
  }

  auto stop_reading() noexcept -> void { this->reading_thread->request_stop(); }

  auto join() noexcept -> void { reading_thread->join(); }

private:
  operator reader<ReaderState::Reading>()
    requires(T == ReaderState::Initialized)
  {
    return reader<ReaderState::Reading>(std::move(*this));
  }
  lf_queue_write write_queue;
  udp_socket<SocketType::Receiever> socket;

  std::unique_ptr<std::jthread> reading_thread;

  constexpr static uintptr_t WAKEUP_EVENT_ID = 1;

  constexpr static auto MAX_NUM_EVENTS = 100uz;

  std::shared_ptr<diag_internal> diagnostics =
      std::make_shared<diag_internal>();
};
