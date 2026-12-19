#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Benchmark protocol: pipelined HTTP GET requests without bodies.
static const char response[] = "HTTP/1.1 200 OK\r\n"
                               "Content-Length: 2\r\n"
                               "Connection: keep-alive\r\n\r\nOK";
enum { response_len = sizeof(response) - 1 };

struct http_stream {
  unsigned pending, sent, header_bytes;
  uint32_t tail;
};

static inline int consume_headers(struct http_stream *s, const char *buf,
                                  size_t len) {
  for (size_t i = 0; i < len; ++i) {
    if (++s->header_bytes > 16384)
      return -1;
    s->tail = (s->tail << 8) | (unsigned char)buf[i];
    if (s->header_bytes == 4 && s->tail != 0x47455420) // "GET "
      return -1;
    if (s->tail == 0x0d0a0d0a) {
      ++s->pending;
      s->header_bytes = s->tail = 0;
    }
  }
  return 0;
}

static inline int advance_response(struct http_stream *s, unsigned written) {
  s->sent += written;
  if (s->sent < response_len)
    return 0;
  s->sent = 0;
  --s->pending;
  return 1;
}
