#pragma once

#include <cstdint>
struct MarketUpdate {
  uint64_t seq;
  uint64_t send_timestamp_ns;
  double price;
  uint32_t size;
};

// queue element: wire update plus the kernel receive stamp (SO_TIMESTAMP,
// wall-clock epoch ns like send_timestamp_ns); 0 when the kernel gave none
struct stamped_update {
  MarketUpdate update;
  uint64_t kernel_recv_ns;
};
