// Plain HTTP server on 127.0.0.1 that stands in for the Kubernetes API server in the tests.
#pragma once

#include <arpa/inet.h>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

struct http_request {
  std::string method;
  std::string target;
  std::string headers; // raw, with the request line
  std::string body;
};

class fake_api_server
{
public:
  // The handler runs on a thread per connection and writes the response to the socket, which closes when it returns.
  using handler = std::function<void(int fd, const http_request& request)>;

  explicit fake_api_server(handler on_request_) : on_request(std::move(on_request_))
  {
    listener         = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in addr = {};
    addr.sin_family  = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size       = sizeof(addr);
    if (bind(listener, reinterpret_cast<sockaddr*>(&addr), size) != 0 || listen(listener, 8) != 0 ||
        getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &size) != 0) {
      std::abort();
    }
    port     = ntohs(addr.sin_port);
    acceptor = std::thread([this] {
      for (int fd; (fd = accept(listener, nullptr, nullptr)) >= 0;) {
        connections.emplace_back([this, fd] {
          http_request request;
          if (read_request(fd, request)) {
            on_request(fd, request);
          }
          close(fd);
        });
      }
    });
  }

  // The handlers must have returned or be about to: this waits for them.
  ~fake_api_server()
  {
    shutdown(listener, SHUT_RDWR);
    acceptor.join();
    for (auto& c : connections) {
      c.join();
    }
    close(listener);
  }

  std::string url() const { return "http://127.0.0.1:" + std::to_string(port); }

  static void write(int fd, const std::string& data) { send(fd, data.data(), data.size(), MSG_NOSIGNAL); }

  static void reply(int fd, int code, const std::string& body)
  {
    write(fd,
          "HTTP/1.1 " + std::to_string(code) + " X\r\nContent-Type: application/json\r\nContent-Length: " +
              std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
  }

  // Starts a watch response. The events follow as lines through write().
  static void start_stream(int fd)
  {
    write(fd, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n");
  }

private:
  static bool read_request(int fd, http_request& request)
  {
    std::string data;
    size_t      end;
    char        buf[4096];
    while ((end = data.find("\r\n\r\n")) == std::string::npos) {
      const ssize_t n = recv(fd, buf, sizeof(buf), 0);
      if (n <= 0) {
        return false;
      }
      data.append(buf, n);
    }
    request.headers     = data.substr(0, end + 2);
    request.body        = data.substr(end + 4);
    const size_t space  = data.find(' ');
    request.method      = data.substr(0, space);
    request.target      = data.substr(space + 1, data.find(' ', space + 1) - space - 1);
    const size_t length = request.headers.find("Content-Length: ");
    const size_t size   = length == std::string::npos ? 0 : std::stoul(request.headers.substr(length + 16));
    while (request.body.size() < size) {
      const ssize_t n = recv(fd, buf, sizeof(buf), 0);
      if (n <= 0) {
        return false;
      }
      request.body.append(buf, n);
    }
    return true;
  }

  handler                  on_request;
  int                      listener = -1;
  int                      port     = 0;
  std::thread              acceptor;
  std::vector<std::thread> connections;
};
