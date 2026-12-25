#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// Callbacks of the messages from the hook. They run on the thread of run(), so they must not block for long.
struct hook_events {
  std::function<void(std::string e2_node_id, bool e2_up)>                         on_hello;
  std::function<void(uint16_t id, uint8_t outcome, uint16_t revision, uint8_t reason)> on_result;
  std::function<void(uint16_t id, uint16_t revision)>                              on_resynced;
  std::function<void()>                                                            on_lost;
  std::function<void(uint8_t stream, uint32_t seq, std::vector<uint8_t> payload)> on_data;
  // The connection ended, whether or not the hook said Hello.
  std::function<void()> on_disconnected;
};

// Socket I/O with the E2 hook of the DU. It holds no policy: the owner decides what to send and when.
class hook_client
{
public:
  hook_client(std::string socket_path, hook_events events);

  // Connects with a backoff of 1 s to 10 s, reads until the connection ends and reconnects, until stop(). Returns at
  // once if the socket path is invalid.
  void run();
  void stop();

  // Thread-safe. Return false if there is no connection or the write failed.
  bool send_register(const std::vector<uint8_t>& definition);
  bool send_modify(uint16_t ran_function_id, const std::vector<uint8_t>& definition);
  bool send_subscribe(uint8_t stream);

  // Ends the connection after this many seconds without a frame other than Data, 0 for never. Applies to the current
  // connection only. Call it from a callback: a read that already waits keeps its old limit.
  void set_silence_limit(unsigned seconds);

private:
  bool send_frame(const std::vector<uint8_t>& frame);
  bool serve(int fd);

  std::string             socket_path;
  hook_events             events;
  std::mutex              mutex;
  std::condition_variable wake;
  int                     fd      = -1;
  bool                    stopped = false;
  // When set_silence_limit ends the connection, if Data keeps arriving.
  std::optional<std::chrono::steady_clock::time_point> silence_deadline;
};
