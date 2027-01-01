#ifndef MATENOS_NET_H
#define MATENOS_NET_H

#include <stdint.h>

int net_init(void);
int net_arp_probe(void);
int net_ping_gateway(void);
int net_sntp_sync(void);
int net_dns_resolve(const char *host, uint8_t *ip);
int net_http_get(const char *host, int port, const char *path,
                 char *out, int max);
uint32_t net_time_epoch(void);
int net_ready(void);
void net_get_mac(uint8_t *out);

#endif
