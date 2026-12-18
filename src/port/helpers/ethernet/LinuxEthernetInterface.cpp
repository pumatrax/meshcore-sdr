#include "LinuxEthernetInterface.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>

int g_companion_tcp_port = ETHERNET_TCP_PORT;
std::string g_companion_listen = "0.0.0.0";
std::string g_companion_peer;
long g_companion_peer_since = 0;

bool LinuxEthernetInterface::begin() {
  listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(g_companion_tcp_port);
  inet_pton(AF_INET, g_companion_listen.c_str(), &a.sin_addr);
  if (bind(listen_fd_, (sockaddr*)&a, sizeof a) != 0 || listen(listen_fd_, 2) != 0) {
    fprintf(stderr, "companion: cannot listen on %s:%d: %s\n", g_companion_listen.c_str(), g_companion_tcp_port,
            strerror(errno));
    close(listen_fd_);
    listen_fd_ = -1;
    return false;
  }
  fcntl(listen_fd_, F_SETFL, O_NONBLOCK);
  fprintf(stderr, "companion: app connections on %s:%d\n", g_companion_listen.c_str(), g_companion_tcp_port);
  return SerialEthernetInterface::begin();
}

void LinuxEthernetInterface::dropClient() {
  if (client_fd_ >= 0) close(client_fd_);
  client_fd_ = -1;
  head_ = tail_ = 0;
  g_companion_peer.clear();
}

void LinuxEthernetInterface::loop() {
  if (listen_fd_ < 0) return;
  sockaddr_in pa{};
  socklen_t pl = sizeof pa;
  int fd = accept(listen_fd_, (sockaddr*)&pa, &pl);
  if (fd >= 0) {
    char ip[32];
    inet_ntop(AF_INET, &pa.sin_addr, ip, sizeof ip);
    fprintf(stderr, "companion: app connected from %s:%d%s\n", ip, ntohs(pa.sin_port),
            client_fd_ >= 0 ? " (replacing the previous one)" : "");
    dropClient();
    fcntl(fd, F_SETFL, O_NONBLOCK);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    client_fd_ = fd;
    g_companion_peer = std::string(ip) + ":" + std::to_string(ntohs(pa.sin_port));
    g_companion_peer_since = (long)time(nullptr);
    onClientConnected();
  }
  fill();
}

// Read what has arrived into the buffer; notice a closed connection.
void LinuxEthernetInterface::fill() {
  if (client_fd_ < 0) return;
  if (head_ == tail_) head_ = tail_ = 0;
  if (tail_ >= sizeof buf_) return;
  ssize_t n = recv(client_fd_, buf_ + tail_, sizeof buf_ - tail_, MSG_DONTWAIT);
  if (n > 0) tail_ += (size_t)n;
  else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
    fprintf(stderr, "companion: app disconnected\n");
    dropClient();
  }
}

int LinuxEthernetInterface::available() {
  if (head_ == tail_) fill();
  return (int)(tail_ - head_);
}

int LinuxEthernetInterface::read() {
  if (head_ == tail_) fill();
  return head_ < tail_ ? buf_[head_++] : -1;
}

size_t LinuxEthernetInterface::write(const uint8_t* buf, size_t size) {
  size_t done = 0;
  while (client_fd_ >= 0 && done < size) {
    ssize_t n = send(client_fd_, buf + done, size - done, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n > 0) { done += (size_t)n; continue; }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
      pollfd p{client_fd_, POLLOUT, 0};
      if (poll(&p, 1, 200) <= 0) break;   // the app is not reading: give up on this frame
      continue;
    }
    dropClient();
  }
  return done;
}
