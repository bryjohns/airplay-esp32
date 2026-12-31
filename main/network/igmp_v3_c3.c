// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Joins the mDNS group with IGMPv3, as computers and phones do.
//
// lwIP only has IGMPv2. On a UniFi network, its report for the mDNS group
// (224.0.0.251) kept other devices from finding each other for 260 s after
// every start of the speaker. An IGMPv3 report for the same group does not.
// Other groups keep IGMPv2, for routers that know nothing newer.
#include <string.h>

#include "lwip/inet_chksum.h"
#include "lwip/ip4.h"
#include "lwip/pbuf.h"
#include "lwip/prot/igmp.h"
#include "lwip/prot/ip.h"

#define IGMP_V3_MEMB_REPORT 0x22
#define TO_INCLUDE          3 // from no source: leaves the group
#define TO_EXCLUDE          4 // no source: joins the group

typedef struct __attribute__((packed)) {
  uint8_t type;
  uint8_t reserved1;
  uint16_t checksum;
  uint16_t reserved2;
  uint16_t records;
  uint8_t record_type;
  uint8_t aux_len;
  uint16_t sources;
  uint8_t group[4];
} igmp_v3_report_t;

err_t __real_ip4_output_if_opt(struct pbuf *p, const ip4_addr_t *src,
                               const ip4_addr_t *dest, u8_t ttl, u8_t tos,
                               u8_t proto, struct netif *netif,
                               void *ip_options, u16_t optlen);

// lwIP sends every IGMP message through this function (see CMakeLists.txt).
err_t __wrap_ip4_output_if_opt(struct pbuf *p, const ip4_addr_t *src,
                               const ip4_addr_t *dest, u8_t ttl, u8_t tos,
                               u8_t proto, struct netif *netif,
                               void *ip_options, u16_t optlen) {
  static const uint8_t mdns[] = {224, 0, 0, 251};
  const uint8_t *v2 = p->payload; // type, 3 bytes, group
  if (proto != IP_PROTO_IGMP || p->len < IGMP_MINLEN ||
      memcmp(v2 + 4, mdns, sizeof(mdns)) != 0) {
    return __real_ip4_output_if_opt(p, src, dest, ttl, tos, proto, netif,
                                    ip_options, optlen);
  }
  igmp_v3_report_t report = {
      .type = IGMP_V3_MEMB_REPORT,
      .records = PP_HTONS(1),
      .record_type = v2[0] == IGMP_LEAVE_GROUP ? TO_INCLUDE : TO_EXCLUDE,
  };
  memcpy(report.group, v2 + 4, sizeof(report.group));
  report.checksum = inet_chksum(&report, sizeof(report));

  struct pbuf *v3 = pbuf_alloc(PBUF_TRANSPORT, sizeof(report), PBUF_RAM);
  if (!v3) {
    return ERR_MEM;
  }
  memcpy(v3->payload, &report, sizeof(report));
  ip4_addr_t routers;
  IP4_ADDR(&routers, 224, 0, 0, 22);
  const err_t err = __real_ip4_output_if_opt(v3, src, &routers, ttl, tos, proto,
                                             netif, ip_options, optlen);
  pbuf_free(v3);
  return err;
}
