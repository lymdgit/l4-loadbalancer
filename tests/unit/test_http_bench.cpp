#include "../../RS_Src/http_bench.h"
#include "test.h"
#include <string>

TEST(partial_and_pipelined_get) {
  http_stream s{};
  const std::string req = "GET / HTTP/1.1\r\nHost: lb\r\n\r\n";
  CHECK_EQ(consume_headers(&s, req.data(), req.size() - 1), 0);
  CHECK_EQ(s.pending, 0u);
  const auto next = "\n" + req;
  CHECK_EQ(consume_headers(&s, next.data(), next.size()), 0);
  CHECK_EQ(s.pending, 2u);
  CHECK_EQ(advance_response(&s, 1), 0);
  CHECK_EQ(s.pending, 2u);
  CHECK_EQ(advance_response(&s, response_len - 1), 1);
  CHECK_EQ(s.pending, 1u);
  CHECK_EQ(s.sent, 0u);
  CHECK_EQ(advance_response(&s, response_len), 1);
  CHECK_EQ(s.pending, 0u);
}

TEST(header_limit) {
  http_stream s{};
  auto oversized = "GET " + std::string(16381, 'x');
  CHECK(consume_headers(&s, oversized.data(), oversized.size()) < 0);
  CHECK_EQ(s.pending, 0u);
}

int main() { return ut::run_all(); }
