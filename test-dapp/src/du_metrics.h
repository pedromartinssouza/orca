// Decoder of the DU cell metrics, layout version 2. The DU hook of OCUDU defines it in
// lib/e2/gateways/e2_ext_du_metrics.h, and the Gateway forwards it unchanged.
#pragma once

#include <cstdint>
#include <optional>
#include <vector>

struct du_metrics {
  uint16_t pci     = 0;
  uint16_t ues     = 0;
  uint64_t dl_kbps = 0; // sum of the UEs
  uint64_t time_us = 0; // when the DU reported the metrics, Unix time in microseconds
};

// Returns nullopt if the version is unknown or the size does not match the UE count.
inline std::optional<du_metrics> decode_du_metrics(const std::vector<uint8_t>& payload)
{
  // Offsets: version 0, time 1, PCI 9, PRBs 11, DL grants 13, UL grants 17, UE count 21, UEs from 23. In a UE: RNTI 0, DL kbps 2,
  // UL kbps 6, DL MCS 10, UL MCS 11.
  constexpr size_t header = 23, ue_size = 12;
  const auto       u16    = [&](size_t at) { return uint16_t(payload[at] << 8 | payload[at + 1]); };
  if (payload.size() < header || payload[0] != 2 || payload.size() != header + ue_size * u16(21)) {
    return std::nullopt;
  }
  du_metrics m;
  m.pci = u16(9);
  m.ues = u16(21);
  for (size_t i = 1; i != 9; ++i) {
    m.time_us = m.time_us << 8 | payload[i];
  }
  for (size_t ue = header; ue != payload.size(); ue += ue_size) {
    m.dl_kbps += uint32_t{u16(ue + 2)} << 16 | u16(ue + 4);
  }
  return m;
}
