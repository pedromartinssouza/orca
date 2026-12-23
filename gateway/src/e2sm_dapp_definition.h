#pragma once

#include <cstdint>
#include <string>
#include <vector>

inline constexpr char e2sm_dapp_short_name[]  = "E2SM-DAPP";
inline constexpr char e2sm_dapp_oid[]         = "1.3.6.1.4.1.53148.1.1.255.3";
inline constexpr char e2sm_dapp_description[] = "DAPP Service Model for E2/E3 bridge";

// A dApp and the E3 RAN Functions it subscribes to.
struct dapp_subscription {
  uint32_t              dapp_id = 0;
  std::vector<uint32_t> e3_ran_functions;
};

// Returns the APER encoding of E2SM-DAPP-RANFunctionDefinition, or an empty vector if the encoder fails. With no dApps
// the definition has no Report. Otherwise it has one Report style that lists the dApps in ascending ID order.
std::vector<uint8_t> encode_e2sm_dapp_ran_function_definition(const std::vector<dapp_subscription>& dapps);
