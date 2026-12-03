#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Registration state of the running Gateway, read by "gateway --check-ready".
inline constexpr char state_file[] = "/tmp/gateway.state";

// Keeps the E2SM-DAPP RAN Function registered with the E2 hook of the DU. Returns only if the socket path is invalid.
void run_e2_client(const std::string& socket_path, const std::vector<uint8_t>& definition);
