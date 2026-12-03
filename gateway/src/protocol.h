// Socket protocol v1 between the Gateway and the E2 hook of the DU.
//
// Frame: u32 length of the rest of the frame, u8 version, u8 type, payload. Integers are big endian. Strings carry a u16
// length and blobs a u32 length.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace protocol {

constexpr uint8_t  version          = 1;
constexpr uint32_t max_frame_length = 64 * 1024;

// Message types the Gateway uses. All but reg flow from the hook to the Gateway.
enum type : uint8_t { hello = 1, reg = 2, result = 5, resynced = 6, lost = 7 };

enum outcome : uint8_t { confirmed = 0, rejected = 1, pending = 2 };

// Reads a frame without its length field. A read past the end clears ok and returns zero or an empty string.
class reader
{
public:
  explicit reader(const std::vector<uint8_t>& frame_) : frame(frame_) {}

  bool ok = true;

  // Returns true if every read succeeded and nothing is left.
  bool complete() const { return ok && pos == frame.size(); }

  uint8_t u8() { return has(1) ? frame[pos++] : 0; }
  uint16_t u16()
  {
    uint16_t high = u8();
    return high << 8 | u8();
  }
  std::string str()
  {
    size_t len = u16();
    if (!has(len)) {
      return {};
    }
    pos += len;
    return {frame.begin() + (pos - len), frame.begin() + pos};
  }

private:
  bool has(size_t n) { return ok = ok && frame.size() - pos >= n; }

  const std::vector<uint8_t>& frame;
  size_t                      pos = 0;
};

// Returns a Register frame.
inline std::vector<uint8_t> encode_register(const std::string& oid, const std::vector<uint8_t>& definition)
{
  std::vector<uint8_t> out;
  auto                 put = [&out](uint32_t value, int nof_bytes) {
    while (nof_bytes-- > 0) {
      out.push_back(value >> (8 * nof_bytes));
    }
  };
  put(2 + 2 + oid.size() + 4 + definition.size(), 4);
  put(version, 1);
  put(reg, 1);
  put(oid.size(), 2);
  out.insert(out.end(), oid.begin(), oid.end());
  put(definition.size(), 4);
  out.insert(out.end(), definition.begin(), definition.end());
  return out;
}

} // namespace protocol
