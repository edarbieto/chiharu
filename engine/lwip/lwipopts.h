// lwIP for the tunnel: IPv4, UDP and TCP over the raw API, no OS layer
// (NO_SYS). The engine calls it under one lock and drives its timers.
#pragma once

#define NO_SYS                 1
#define LWIP_SOCKET            0
#define LWIP_NETCONN           0
#define SYS_LIGHTWEIGHT_PROT   0
#define LWIP_IPV4              1
#define LWIP_IPV6              0
#define LWIP_ARP               0
#define LWIP_ETHERNET          0
#define LWIP_ICMP              1
#define LWIP_RAW               0
#define LWIP_DHCP              0
#define LWIP_AUTOIP            0
#define LWIP_IGMP              0
#define LWIP_DNS               0
#define LWIP_UDP               1
#define LWIP_TCP               1
#define LWIP_STATS             0
#define LWIP_NETIF_LOOPBACK    0

// Heap instead of lwIP's own pools: the Switch has memory to spare, and a
// stream's bursts shouldn't run into a fixed pool.
#define MEM_LIBC_MALLOC        1
#define MEMP_MEM_MALLOC        1
#define MEM_ALIGNMENT          8

// Tailscale's MTU is 1280: 1240 bytes of TCP payload.
#define TCP_MSS                1240
#define TCP_WND                (32 * TCP_MSS)
#define TCP_SND_BUF            (32 * TCP_MSS)
#define TCP_SND_QUEUELEN       (4 * TCP_SND_BUF / TCP_MSS)
#define TCP_QUEUE_OOSEQ        1
#define LWIP_TCP_SACK_OUT      1
#define MEMP_NUM_TCP_PCB       16
#define MEMP_NUM_UDP_PCB       16
#define PBUF_POOL_SIZE         256

// Consoles may send datagrams the tunnel's MTU splits.
#define IP_REASSEMBLY          1
#define IP_FRAG                1
#define IP_REASS_MAX_PBUFS     64

#define LWIP_RAND()            ((u32_t)chiharu_lwip_random())
#define LWIP_NOASSERT_ON_ERROR 1
#define LWIP_DEBUG             0

#ifdef __cplusplus
extern "C" {
#endif
unsigned int chiharu_lwip_random(void);
#ifdef __cplusplus
}
#endif
