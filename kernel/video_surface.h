// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

namespace idroid::avc {

// A shutdown of the command socket cannot revoke an already mapped RAM
// range. Give the writer and the cancelling thread a single byte to race
// for. Whichever reads it owns the range. A late reader gets EAGAIN or EOF.
// If Android claimed it first, the last read end closes after the final
// plane write (also on exception or process death), independently of the
// socket. The guest keeps its pixel buffer locked until this function exits.
enum class Transfer { Fallback, Complete, Failed };

inline Transfer write_surface(int socket, int ram, uint32_t start, uint32_t uv) {
  int fence[2];
  if (pipe2(fence, O_CLOEXEC | O_NONBLOCK)) return Transfer::Fallback;
  uint8_t mode = 1;
  if (write(fence[1], &mode, 1) != 1) {
    close(fence[0]);
    close(fence[1]);
    return Transfer::Fallback;
  }

  uint32_t offsets[] = {__builtin_bswap32(start), __builtin_bswap32(uv)};
  iovec io[] = {{&mode, 1}, {offsets, sizeof offsets}};
  int rights[] = {fence[0], ram};
  alignas(cmsghdr) char data[CMSG_SPACE(sizeof rights)]{};
  msghdr message{};
  message.msg_iov = io;
  message.msg_iovlen = 2;
  message.msg_control = data;
  message.msg_controllen = sizeof data;
  cmsghdr* hdr = CMSG_FIRSTHDR(&message);
  hdr->cmsg_level = SOL_SOCKET;
  hdr->cmsg_type = SCM_RIGHTS;
  hdr->cmsg_len = CMSG_LEN(sizeof rights);
  memcpy(CMSG_DATA(hdr), rights, sizeof rights);
  ssize_t sent = sendmsg(socket, &message, MSG_NOSIGNAL);
  uint32_t ack;
  bool done = sent == 1 + sizeof offsets &&
              recv(socket, &ack, sizeof ack, MSG_WAITALL) == sizeof ack && ack == __builtin_bswap32(1u);
  if (!done && sent > 0) {
    uint8_t token;
    ssize_t n;
    do {
      n = read(fence[0], &token, 1);
    } while (n < 0 && errno == EINTR);
    close(fence[0]);
    if (n != 1) {
      // The worker has started copying. A socket timeout or an interrupted
      // poll is not evidence that its independent memory writes stopped.
      pollfd writer{fence[1], 0, 0};
      while (poll(&writer, 1, -1) < 0 && errno == EINTR) {}
    }
  } else {
    close(fence[0]);
  }
  close(fence[1]);
  if (sent <= 0) return Transfer::Fallback;
  return done ? Transfer::Complete : Transfer::Failed;
}

}  // namespace idroid::avc
