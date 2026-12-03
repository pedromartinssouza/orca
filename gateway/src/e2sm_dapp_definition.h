#pragma once

#include <cstdint>
#include <vector>

inline constexpr char e2sm_dapp_short_name[]  = "E2SM-DAPP";
inline constexpr char e2sm_dapp_oid[]         = "1.3.6.1.4.1.53148.1.1.255.3";
inline constexpr char e2sm_dapp_description[] = "DAPP Service Model for E2/E3 bridge";

// Returns the APER encoding of E2SM-DAPP-RANFunctionDefinition, or an empty vector if the encoder fails.
std::vector<uint8_t> encode_e2sm_dapp_ran_function_definition();
