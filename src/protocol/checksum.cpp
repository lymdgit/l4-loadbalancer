/**
 * @file checksum.cpp
 * @brief 校验和全量计算实现
 */

#include "protocol/checksum.h"

#include <arpa/inet.h>
#include <cstring>

namespace l4lb {

// ============================================================================
// IpChecksum
// ============================================================================

// Read unaligned wire data without aliasing it as uint16_t objects.
static uint16_t finish(const uint8_t *data, size_t len, uint32_t sum) {
  while (len >= 2) {
    uint16_t word;
    std::memcpy(&word, data, sizeof(word));
    sum += word;
    data += 2;
    len -= 2;
  }
  if (len)
    sum += htons(uint16_t(*data) << 8);
  while (sum >> 16)
    sum = (sum & 0xffff) + (sum >> 16);
  return static_cast<uint16_t>(~sum);
}

uint16_t IpChecksum::calculate(const uint8_t *data, size_t len) {
  return finish(data, len, 0);
}

uint16_t L4Checksum::calculate(const IPv4Header &ip, const uint8_t *data,
                               uint16_t len) {
  return finish(data, len, calculate_pseudo_header_sum(
      ip.src_ip, ip.dst_ip, ip.protocol, len));
}

void IpChecksum::update(IPv4Header *ip) {
  ip->checksum = 0;
  ip->checksum =
      calculate(reinterpret_cast<uint8_t *>(ip), ip->get_header_len());
}

// ============================================================================
// L4Checksum
// ============================================================================

uint32_t L4Checksum::calculate_pseudo_header_sum(uint32_t src_ip,
                                                 uint32_t dst_ip,
                                                 uint8_t protocol,
                                                 uint16_t length) {
  uint32_t sum = 0;
  sum += (src_ip >> 16) + (src_ip & 0xFFFF);
  sum += (dst_ip >> 16) + (dst_ip & 0xFFFF);
  sum += htons(protocol);
  sum += htons(length);
  return sum;
}

void L4Checksum::recalculate_ip_checksum(IPv4Header *ip) {
  ip->checksum = 0;
  ip->checksum = IpChecksum::calculate(reinterpret_cast<uint8_t *>(ip),
                                       ip->get_header_len());
}

void L4Checksum::recalculate_tcp_checksum(IPv4Header *ip, TcpHeader *tcp,
                                          size_t tcp_len) {
  tcp->checksum = 0;
  tcp->checksum = calculate(*ip, reinterpret_cast<const uint8_t *>(tcp),
                            static_cast<uint16_t>(tcp_len));
}

void L4Checksum::recalculate_udp_checksum(IPv4Header *ip, UdpHeader *udp) {
  udp->checksum = 0;
  udp->checksum = calculate(*ip, reinterpret_cast<const uint8_t *>(udp),
                            udp->get_length());
  if (udp->checksum == 0)
    udp->checksum = 0xFFFF;
}

} // namespace l4lb
