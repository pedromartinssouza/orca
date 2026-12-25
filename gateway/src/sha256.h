#pragma once

#include <string>

// Returns the SHA-256 of the data in lowercase hex, or an empty string if OpenSSL fails.
std::string sha256_hex(const std::string& data);
