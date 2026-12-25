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

// Message types the Gateway uses. reg, modify and subscribe flow to the hook, the others from it.
enum type : uint8_t { hello = 1, reg = 2, modify = 3, result = 5, resynced = 6, lost = 7, subscribe = 8, data = 9 };

// Stream of the DU cell metrics in Subscribe and Data.
constexpr uint8_t du_metrics_stream = 1;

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
  uint32_t u32()
  {
    uint32_t high = u16();
    return high << 16 | u16();
  }
  std::vector<uint8_t> blob()
  {
    size_t len = u32();
    if (!has(len)) {
      return {};
    }
    pos += len;
    return {frame.begin() + (pos - len), frame.begin() + pos};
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

// Builds a frame from its type and payload.
inline std::vector<uint8_t> encode_frame(type t, const std::vector<uint8_t>& payload)
{
  std::vector<uint8_t> out;
  const uint32_t       len = 2 + payload.size();
  for (int shift = 24; shift >= 0; shift -= 8) {
    out.push_back(len >> shift);
  }
  out.push_back(version);
  out.push_back(t);
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

inline void put_blob(std::vector<uint8_t>& out, const std::vector<uint8_t>& blob)
{
  for (int shift = 24; shift >= 0; shift -= 8) {
    out.push_back(blob.size() >> shift);
  }
  out.insert(out.end(), blob.begin(), blob.end());
}

// Returns a Register frame.
inline std::vector<uint8_t> encode_register(const std::string& oid, const std::vector<uint8_t>& definition)
{
  std::vector<uint8_t> payload = {uint8_t(oid.size() >> 8), uint8_t(oid.size())};
  payload.insert(payload.end(), oid.begin(), oid.end());
  put_blob(payload, definition);
  return encode_frame(reg, payload);
}

// Returns a Modify frame.
inline std::vector<uint8_t> encode_modify(uint16_t ran_function_id, const std::vector<uint8_t>& definition)
{
  std::vector<uint8_t> payload = {uint8_t(ran_function_id >> 8), uint8_t(ran_function_id)};
  put_blob(payload, definition);
  return encode_frame(modify, payload);
}

// Returns a Subscribe frame.
inline std::vector<uint8_t> encode_subscribe(uint8_t stream)
{
  return encode_frame(subscribe, {stream});
}

} // namespace protocol
