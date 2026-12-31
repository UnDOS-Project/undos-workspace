#include "../../../userspace-apps/Krecv/kermit.hpp"

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

namespace {
class HostIO final : public kermit::IO {
public:
  int read(uint8_t &byte) override {
    pollfd input{STDIN_FILENO, POLLIN, 0};
    int ready;
    do { ready = poll(&input, 1, 1000); } while (ready < 0 && errno == EINTR);
    if (ready <= 0) return ready;
    return ::read(STDIN_FILENO, &byte, 1) == 1 ? 1 : -1;
  }
  bool send(const uint8_t *bytes, size_t count) override {
    return all(STDOUT_FILENO, bytes, count);
  }
  bool open(const char *name) override {
    snprintf(path_, sizeof(path_), "%s", name);
    file_ = ::open(path_, O_WRONLY | O_CREAT | O_EXCL, 0600);
    return file_ >= 0;
  }
  bool write(const uint8_t *bytes, size_t count) override {
    return all(file_, bytes, count);
  }
  bool close(bool discard) override {
    const bool synced = discard || fsync(file_) == 0;
    const bool closed = ::close(file_) == 0;
    return (discard ? unlink(path_) == 0 : true) && synced && closed;
  }
private:
  static bool all(int fd, const uint8_t *bytes, size_t count) {
    while (count) {
      const auto sent = ::write(fd, bytes, count);
      if (sent <= 0) return false;
      bytes += sent;
      count -= static_cast<size_t>(sent);
    }
    return true;
  }
  int file_ = -1;
  char path_[92]{};
};
}

int main() {
  HostIO io;
  kermit::Receiver receiver(io);
  if (receiver.run()) return 0;
  fprintf(stderr, "%s\n", receiver.error());
  return 1;
}
