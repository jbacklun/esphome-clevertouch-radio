#include "clevertouch_net.h"

#include <cstdio>

#include "esphome/core/defines.h"

#ifdef USE_NETWORK
#include <cerrno>
#include <fcntl.h>
#include <lwip/inet.h>
#include <lwip/sockets.h>
#endif

namespace esphome::clevertouch_radio {

std::string ip_text(uint32_t ip) {
  const uint8_t *b = (const uint8_t *) &ip;  // network byte order: first byte first
  char buf[16];
  snprintf(buf, sizeof(buf), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
  return buf;
}

#ifdef USE_NETWORK

bool NetSocket::open(uint16_t port) {
  this->close();
  int fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0)
    return false;
  int on = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
  ::setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
  struct sockaddr_in addr {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (::bind(fd, (struct sockaddr *) &addr, sizeof(addr)) != 0) {
    ::close(fd);
    return false;
  }
  int flags = ::fcntl(fd, F_GETFL, 0);
  ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  this->fd_ = fd;
  return true;
}

void NetSocket::close() {
  if (this->fd_ >= 0)
    ::close(this->fd_);
  this->fd_ = -1;
}

bool NetSocket::send_to(uint32_t ip, uint16_t port, const std::vector<uint8_t> &data) {
  if (this->fd_ < 0)
    return false;
  struct sockaddr_in addr {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = ip;
  return ::sendto(this->fd_, data.data(), data.size(), 0, (struct sockaddr *) &addr, sizeof(addr)) == (int) data.size();
}

bool NetSocket::send_broadcast(uint16_t port, const std::vector<uint8_t> &data) {
  return this->send_to(htonl(INADDR_BROADCAST), port, data);
}

int NetSocket::receive(uint8_t *buf, size_t cap, uint32_t &ip, uint16_t &port) {
  if (this->fd_ < 0)
    return -1;
  struct sockaddr_in addr {};
  socklen_t len = sizeof(addr);
  int n = ::recvfrom(this->fd_, buf, cap, 0, (struct sockaddr *) &addr, &len);
  if (n < 0)
    return (errno == EWOULDBLOCK || errno == EAGAIN) ? 0 : -1;
  ip = addr.sin_addr.s_addr;
  port = ntohs(addr.sin_port);
  return n;
}

#else  // no network component: several ESPs aren't possible

bool NetSocket::open(uint16_t port) { return false; }
void NetSocket::close() {}
bool NetSocket::send_to(uint32_t ip, uint16_t port, const std::vector<uint8_t> &data) { return false; }
bool NetSocket::send_broadcast(uint16_t port, const std::vector<uint8_t> &data) { return false; }
int NetSocket::receive(uint8_t *buf, size_t cap, uint32_t &ip, uint16_t &port) { return -1; }

#endif

}  // namespace esphome::clevertouch_radio
