#pragma once

// A UDP socket for the messages between a master and its radio nodes: plain
// lwIP, non-blocking, opened once the network is up. IPv4 addresses are kept
// in network byte order, as lwIP has them.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace esphome::clevertouch_radio {

class NetSocket {
 public:
  ~NetSocket() { this->close(); }
  // Bound to port on every interface, broadcast allowed. False if it can't be.
  bool open(uint16_t port);
  void close();
  bool is_open() const { return this->fd_ >= 0; }
  bool send_to(uint32_t ip, uint16_t port, const std::vector<uint8_t> &data);
  bool send_broadcast(uint16_t port, const std::vector<uint8_t> &data);
  // One waiting datagram into buf: its length, 0 if none waiting, -1 on an error.
  int receive(uint8_t *buf, size_t cap, uint32_t &ip, uint16_t &port);

 private:
  int fd_{-1};
};

// "192.168.1.20".
std::string ip_text(uint32_t ip);

}  // namespace esphome::clevertouch_radio
