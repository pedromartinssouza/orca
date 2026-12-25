#include "sha256.h"

#include <openssl/evp.h>

std::string sha256_hex(const std::string& data)
{
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned      size = 0;
  if (EVP_Digest(data.data(), data.size(), digest, &size, EVP_sha256(), nullptr) != 1) {
    return {};
  }
  static const char hex[] = "0123456789abcdef";
  std::string       out;
  for (unsigned i = 0; i != size; ++i) {
    out += hex[digest[i] >> 4];
    out += hex[digest[i] & 15];
  }
  return out;
}
