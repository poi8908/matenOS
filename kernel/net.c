#include "net.h"
#include "io.h"
#include "pci.h"
#include "serial.h"
#include "string.h"
#include "timer.h"

#define RTL8139_VENDOR 0x10EC
#define RTL8139_DEVICE 0x8139

#define RTL_IDR0     0x00
#define RTL_TSD0     0x10
#define RTL_TSAD0    0x20
#define RTL_RBSTART  0x30
#define RTL_CR       0x37
#define RTL_CAPR     0x38
#define RTL_IMR      0x3C
#define RTL_ISR      0x3E
#define RTL_TCR      0x40
#define RTL_RCR      0x44
#define RTL_CONFIG1  0x52

#define RX_PHYS  0x00400000u
#define TX_PHYS  0x00410000u
#define RX_SIZE  8192

#define ARP_CACHE_SIZE 4
#define PING_ID 0x4D41

typedef struct {
    uint8_t ip[4];
    uint8_t mac[6];
    int valid;
} arp_entry;

static uint16_t io_base;
static uint8_t mac[6];
static int ready;
static uint16_t rx_offset;
static uint8_t our_ip[4] = { 10, 0, 2, 15 };
static uint8_t gw_ip[4] = { 10, 0, 2, 2 };
static uint8_t gw_mac[6];
static int have_gw;
static int tx_slot;
static arp_entry arp_cache[ARP_CACHE_SIZE];
static int arp_next;
static int ping_reply;
static uint16_t ping_seq;
static int sntp_reply;
static uint32_t sntp_epoch;
static uint32_t sntp_tick;
static int sntp_valid;
static uint8_t ntp_ip[4] = { 162, 159, 200, 1 };
static const uint16_t sntp_port = 12345;

#define TCP_RX_SIZE 16384
#define TCP_MSS 1460
#define TCP_WINDOW 8192

static uint8_t tcp_peer_ip[4];
static uint8_t tcp_peer_mac[6];
static uint16_t tcp_peer_port;
static uint16_t tcp_local_port;
static uint32_t tcp_snd_nxt;
static uint32_t tcp_rcv_nxt;
static uint32_t tcp_last_ack;
static int tcp_state;
static uint8_t tcp_rxbuf[TCP_RX_SIZE];
static int tcp_rxlen;
static int tcp_fin;

static uint8_t dns_server[4] = { 10, 0, 2, 3 };
static uint16_t dns_port = 53000;
static uint16_t dns_id;
static uint8_t dns_reply_ip[4];
static uint8_t dns_ips[4][4];
static int dns_ip_count;
static int dns_reply;

static void put_hex8(uint8_t v)
{
    static const char hex[] = "0123456789ABCDEF";
    serial_putc(hex[v >> 4]);
    serial_putc(hex[v & 15]);
}

static void put_dec(int n)
{
    char buf[12];
    int p = 0;
    if (n == 0) { serial_putc('0'); return; }
    while (n > 0) { buf[p++] = (char)('0' + n % 10); n /= 10; }
    while (p > 0) serial_putc(buf[--p]);
}

static void put_ip(const uint8_t *ip)
{
    int i;
    for (i = 0; i < 4; i++) {
        put_dec(ip[i]);
        if (i != 3) serial_putc('.');
    }
}

static void put_mac(const uint8_t *m)
{
    int i;
    for (i = 0; i < 6; i++) {
        if (i) serial_putc(':');
        put_hex8(m[i]);
    }
}

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t sum16(const uint8_t *data, int len, uint32_t sum)
{
    while (len > 1) {
        sum += ((uint16_t)data[0] << 8) | data[1];
        data += 2;
        len -= 2;
    }
    if (len)
        sum += (uint16_t)data[0] << 8;
    return sum;
}

static uint16_t checksum(const uint8_t *data, int len)
{
    uint32_t sum = sum16(data, len, 0);
    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);
    return (uint16_t)(~sum & 0xFFFFu);
}

static int ip_equal(const uint8_t *a, const uint8_t *b)
{
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}

static void rx_clear(void)
{
    rx_offset = 0;
    outw(io_base + RTL_CAPR, 0);
    outl(io_base + RTL_ISR, 0xFFFF);
}

static int send_frame(const void *data, int len)
{
    int i;
    uint8_t *tx = (uint8_t *)(TX_PHYS + (uint32_t)tx_slot * 2048u);
    uint16_t tsad = (uint16_t)(RTL_TSAD0 + tx_slot * 4);
    uint16_t tsd = (uint16_t)(RTL_TSD0 + tx_slot * 4);
    if (len < 60) {
        memcpy(tx, data, len);
        memset(tx + len, 0, 60 - len);
        len = 60;
    } else {
        memcpy(tx, data, len);
    }
    outl(io_base + tsad, TX_PHYS + (uint32_t)tx_slot * 2048u);
    outl(io_base + tsd, (uint32_t)len);
    tx_slot = (tx_slot + 1) & 3;
    for (i = 0; i < 2000000; i++) {
        if (inw(io_base + RTL_ISR) & 0x04) {
            outw(io_base + RTL_ISR, 0x04);
            return 1;
        }
    }
    serial_write("net: tx timeout\n");
    return 0;
}


static void put_2(int v)
{
    serial_putc((char)('0' + (v / 10) % 10));
    serial_putc((char)('0' + v % 10));
}

static uint32_t get32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static void put_datetime(uint32_t epoch, int tz_offset)
{
    uint32_t local = epoch + (uint32_t)tz_offset;
    uint32_t days = local / 86400u;
    uint32_t secs = local % 86400u;
    int z = (int)days + 719468;
    int era = (z >= 0 ? z : z - 146096) / 146097;
    int doe = z - era * 146097;
    int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int y = yoe + era * 400;
    int doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int mp = (5 * doy + 2) / 153;
    int d = doy - (153 * mp + 2) / 5 + 1;
    int m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2);
    put_dec(y);
    serial_putc('-'); put_2(m);
    serial_putc('-'); put_2(d);
    serial_putc(' '); put_2((int)(secs / 3600));
    serial_putc(':'); put_2((int)((secs / 60) % 60));
    serial_putc(':'); put_2((int)(secs % 60));
}

static void arp_cache_add(const uint8_t *ip, const uint8_t *m)
{
    int i;
    for (i = 0; i < ARP_CACHE_SIZE; i++) {
        if (arp_cache[i].valid && ip_equal(arp_cache[i].ip, ip)) {
            memcpy(arp_cache[i].mac, m, 6);
            return;
        }
    }
    i = arp_next;
    arp_next = (arp_next + 1) % ARP_CACHE_SIZE;
    memcpy(arp_cache[i].ip, ip, 4);
    memcpy(arp_cache[i].mac, m, 6);
    arp_cache[i].valid = 1;
}

static int arp_lookup(const uint8_t *ip, uint8_t *m)
{
    int i;
    for (i = 0; i < ARP_CACHE_SIZE; i++) {
        if (arp_cache[i].valid && ip_equal(arp_cache[i].ip, ip)) {
            memcpy(m, arp_cache[i].mac, 6);
            return 1;
        }
    }
    return 0;
}

static void arp_request_for(const uint8_t *target)
{
    uint8_t pkt[60];
    int i;
    for (i = 0; i < 6; i++) pkt[i] = 0xFF;
    memcpy(pkt + 6, mac, 6);
    pkt[12] = 0x08; pkt[13] = 0x06;
    put16(pkt + 14, 0x0001);
    put16(pkt + 16, 0x0800);
    pkt[18] = 6; pkt[19] = 4;
    put16(pkt + 20, 0x0001);
    memcpy(pkt + 22, mac, 6);
    memcpy(pkt + 28, our_ip, 4);
    memset(pkt + 32, 0, 6);
    memcpy(pkt + 38, target, 4);
    send_frame(pkt, 42);
}

static void arp_reply_to(const uint8_t *dst_mac, const uint8_t *dst_ip)
{
    uint8_t pkt[60];
    memcpy(pkt, dst_mac, 6);
    memcpy(pkt + 6, mac, 6);
    pkt[12] = 0x08; pkt[13] = 0x06;
    put16(pkt + 14, 0x0001);
    put16(pkt + 16, 0x0800);
    pkt[18] = 6; pkt[19] = 4;
    put16(pkt + 20, 0x0002);
    memcpy(pkt + 22, mac, 6);
    memcpy(pkt + 28, our_ip, 4);
    memcpy(pkt + 32, dst_mac, 6);
    memcpy(pkt + 38, dst_ip, 4);
    send_frame(pkt, 42);
}

static void ipv4_send(const uint8_t *dst_mac, const uint8_t *dst_ip,
                      uint8_t proto, const uint8_t *payload, int payload_len)
{
    uint8_t pkt[1600];
    uint8_t *ip = pkt + 14;
    int total = 20 + payload_len;
    int i;

    memcpy(pkt, dst_mac, 6);
    memcpy(pkt + 6, mac, 6);
    pkt[12] = 0x08; pkt[13] = 0x00;

    ip[0] = 0x45;
    ip[1] = 0x00;
    put16(ip + 2, (uint16_t)total);
    put16(ip + 4, 0x4D41);
    put16(ip + 6, 0x4000);
    ip[8] = 64;
    ip[9] = proto;
    ip[10] = 0; ip[11] = 0;
    memcpy(ip + 12, our_ip, 4);
    memcpy(ip + 16, dst_ip, 4);
    put16(ip + 10, checksum(ip, 20));

    for (i = 0; i < payload_len; i++)
        ip[20 + i] = payload[i];

    send_frame(pkt, 14 + total);
}

static void icmp_send(const uint8_t *dst_mac, const uint8_t *dst_ip, uint16_t seq)
{
    uint8_t buf[64];
    static const char text[] = "matenOS ping";
    int len = (int)sizeof(text) - 1;
    int i;

    buf[0] = 8;             /* echo request */
    buf[1] = 0;
    buf[2] = 0; buf[3] = 0;
    put16(buf + 4, PING_ID);
    put16(buf + 6, seq);
    for (i = 0; i < len; i++)
        buf[8 + i] = (uint8_t)text[i];
    put16(buf + 2, checksum(buf, 8 + len));
    ipv4_send(dst_mac, dst_ip, 1, buf, 8 + len);
}


static void udp_send(const uint8_t *dst_mac, const uint8_t *dst_ip,
                     uint16_t src_port, uint16_t dst_port,
                     const void *payload, int payload_len)
{
    uint8_t buf[64];
    int total = 8 + payload_len;
    if (payload_len > 56)
        payload_len = 56;
    memcpy(buf + 8, payload, payload_len);
    put16(buf + 0, src_port);
    put16(buf + 2, dst_port);
    put16(buf + 4, (uint16_t)total);
    put16(buf + 6, 0); /* IPv4 UDP checksum optional */
    ipv4_send(dst_mac, dst_ip, 17, buf, total);
}

static uint16_t tcp_checksum(const uint8_t *seg, int len)
{
    uint32_t sum = 0;
    sum = sum16(our_ip, 4, sum);
    sum = sum16(tcp_peer_ip, 4, sum);
    sum += 6;
    sum += (uint32_t)len;
    sum = sum16(seg, len, sum);
    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);
    return (uint16_t)(~sum & 0xFFFFu);
}

static void tcp_send_segment(uint8_t flags, uint32_t seq, uint32_t ack,
                             const uint8_t *data, int len)
{
    uint8_t seg[20 + TCP_MSS];
    int total = 20 + len;

    put16(seg + 0, tcp_local_port);
    put16(seg + 2, tcp_peer_port);
    seg[4] = (uint8_t)(seq >> 24);
    seg[5] = (uint8_t)(seq >> 16);
    seg[6] = (uint8_t)(seq >> 8);
    seg[7] = (uint8_t)seq;
    seg[8] = (uint8_t)(ack >> 24);
    seg[9] = (uint8_t)(ack >> 16);
    seg[10] = (uint8_t)(ack >> 8);
    seg[11] = (uint8_t)ack;
    seg[12] = 0x50;
    seg[13] = flags;
    put16(seg + 14, TCP_WINDOW);
    put16(seg + 16, 0);
    put16(seg + 18, 0);
    if (len > 0)
        memcpy(seg + 20, data, len);
    put16(seg + 16, tcp_checksum(seg, total));
    ipv4_send(tcp_peer_mac, tcp_peer_ip, 6, seg, total);
}

static void tcp_send_ack(void)
{
    tcp_send_segment(0x10, tcp_snd_nxt, tcp_rcv_nxt, 0, 0);
}

static void sntp_send(void)
{
    uint8_t pkt[48];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x1B; /* LI=0, VN=3, mode=3 (client) */
    udp_send(gw_mac, ntp_ip, sntp_port, 123, pkt, 48);
}

static int dns_skip_name(const uint8_t *pkt, int len, int pos)
{
    while (pos < len) {
        uint8_t c = pkt[pos];
        if (c == 0)
            return pos + 1;
        if ((c & 0xC0) == 0xC0)
            return pos + 2;
        pos += 1 + c;
    }
    return len;
}

static void handle_dns(uint8_t *dns, int len)
{
    int pos, qd, an, i;
    if (len < 12 || get16(dns) != dns_id)
        return;
    if ((get16(dns + 2) & 0x000F) != 0)
        return;
    qd = get16(dns + 4);
    an = get16(dns + 6);
    pos = 12;
    for (i = 0; i < qd; i++) {
        pos = dns_skip_name(dns, len, pos);
        pos += 4;
    }
    for (i = 0; i < an && pos + 10 <= len; i++) {
        pos = dns_skip_name(dns, len, pos);
        if (pos + 10 > len)
            return;
        if (get16(dns + pos) == 1 && get16(dns + pos + 2) == 1 &&
            get16(dns + pos + 8) == 4) {
            if (dns_ip_count < 4) {
                memcpy(dns_ips[dns_ip_count], dns + pos + 10, 4);
                if (dns_ip_count == 0)
                    memcpy(dns_reply_ip, dns + pos + 10, 4);
                dns_ip_count++;
            }
            dns_reply = 1;
        }
        pos += 10 + get16(dns + pos + 8);
    }
}

static void handle_udp(uint8_t *udp, int len)
{
    uint16_t sport, dport;
    uint8_t *payload;
    int plen;
    uint32_t ntp_secs;

    if (len < 8)
        return;
    sport = get16(udp + 0);
    dport = get16(udp + 2);
    if (sport == 53 && dport == dns_port) {
        handle_dns(udp + 8, len - 8);
        return;
    }
    if (sport != 123 || dport != sntp_port)
        return;
    payload = udp + 8;
    plen = len - 8;
    if (plen < 48)
        return;
    ntp_secs = get32(payload + 40); /* transmit timestamp */
    if (ntp_secs < 2208988800u)
        return;
    sntp_epoch = ntp_secs - 2208988800u;
    sntp_tick = timer_ticks();
    sntp_valid = 1;
    sntp_reply = 1;
    serial_write("net: SNTP UTC=");
    put_datetime(sntp_epoch, 0);
    serial_write(" CST=");
    put_datetime(sntp_epoch, 8 * 3600);
    serial_putc('\n');
}

static void handle_arp(uint8_t *frame, int len)
{
    uint16_t op;
    uint8_t *sender_mac;
    uint8_t *sender_ip;
    uint8_t *target_ip;
    if (len < 42)
        return;
    op = get16(frame + 20);
    sender_mac = frame + 22;
    sender_ip = frame + 28;
    target_ip = frame + 38;

    if (op == 1 && ip_equal(target_ip, our_ip)) {
        arp_reply_to(sender_mac, sender_ip);
        return;
    }
    if (op != 2)
        return;

    arp_cache_add(sender_ip, sender_mac);
    if (ip_equal(sender_ip, gw_ip)) {
        memcpy(gw_mac, sender_mac, 6);
        have_gw = 1;
        serial_write("net: ARP reply ");
        put_ip(sender_ip);
        serial_write(" mac=");
        put_mac(gw_mac);
        serial_putc('\n');
    }
}

static void handle_tcp(uint8_t *tcp, int len, const uint8_t *src_ip)
{
    uint16_t sport, dport;
    uint32_t seq, ack;
    uint8_t flags;
    int off, plen;

    if (len < 20)
        return;
    sport = get16(tcp + 0);
    dport = get16(tcp + 2);
    seq = get32(tcp + 4);
    ack = get32(tcp + 8);
    off = (tcp[12] >> 4) * 4;
    flags = tcp[13];
    if (dport != tcp_local_port || sport != tcp_peer_port ||
        !ip_equal(src_ip, tcp_peer_ip))
        return;
    if (flags & 0x04) {
        tcp_state = 0;
        return;
    }
    if ((flags & 0x12) == 0x12 && tcp_state == 1) {
        tcp_snd_nxt = ack;
        tcp_rcv_nxt = seq + 1;
        tcp_last_ack = ack;
        tcp_state = 2;
        return;
    }
    if (flags & 0x10) {
        if ((int32_t)(ack - tcp_last_ack) > 0)
            tcp_last_ack = ack;
    }
    if (tcp_state != 2 || off < 20 || off > len)
        return;
    plen = len - off;
    if (plen > 0) {
        if (seq == tcp_rcv_nxt) {
            if (plen > TCP_RX_SIZE - tcp_rxlen)
                plen = TCP_RX_SIZE - tcp_rxlen;
            memcpy(tcp_rxbuf + tcp_rxlen, tcp + off, plen);
            tcp_rxlen += plen;
            tcp_rcv_nxt += (uint32_t)plen;
            tcp_send_ack();
        } else if ((int32_t)(seq - tcp_rcv_nxt) < 0 &&
                   (int32_t)(seq + (uint32_t)plen - tcp_rcv_nxt) > 0) {
            int skip = (int)tcp_rcv_nxt - (int)seq;
            int take = plen - skip;
            if (take > TCP_RX_SIZE - tcp_rxlen)
                take = TCP_RX_SIZE - tcp_rxlen;
            memcpy(tcp_rxbuf + tcp_rxlen, tcp + off + skip, take);
            tcp_rxlen += take;
            tcp_rcv_nxt += (uint32_t)take;
            tcp_send_ack();
        }
    }
    if (flags & 0x01) {
        if (!tcp_fin) {
            tcp_rcv_nxt++;
            tcp_fin = 1;
            tcp_state = 3;
            tcp_send_ack();
        }
    }
}

static void handle_ipv4(uint8_t *frame, int len)
{
    int ihl;
    uint8_t *icmp;
    int icmp_len;

    if (len < 20 || (frame[0] >> 4) != 4)
        return;
    ihl = (frame[0] & 0x0F) * 4;
    if (ihl < 20 || len < ihl)
        return;
    if (frame[9] == 6) {
        handle_tcp(frame + ihl, len - ihl, frame + 12);
        return;
    }
    if (frame[9] == 17) {
        handle_udp(frame + ihl, len - ihl);
        return;
    }
    if (frame[9] != 1)
        return;

    icmp = frame + ihl;
    icmp_len = len - ihl;
    if (icmp_len < 8)
        return;

    if (icmp[0] == 0 && get16(icmp + 4) == PING_ID) {
        ping_seq = get16(icmp + 6);
        ping_reply = 1;
        serial_write("net: ICMP reply from ");
        put_ip(frame + 12);
        serial_write(" seq=");
        put_dec(ping_seq);
        serial_putc('\n');
    }
}

static void handle_frame(uint8_t *frame, int len)
{
    uint16_t type;
    if (len < 14)
        return;
    type = get16(frame + 12);
    if (type == 0x0806) {
        handle_arp(frame, len);
    } else if (type == 0x0800) {
        handle_ipv4(frame + 14, len - 14);
    }
}

static void net_poll_once(void)
{
    uint16_t status = inw(io_base + RTL_ISR);
    uint8_t *rx;
    uint16_t pkt_status, pkt_len;
    if (!(status & 0x01))
        return;
    outw(io_base + RTL_ISR, 0x01);
    rx = (uint8_t *)(RX_PHYS + rx_offset);
    pkt_status = (uint16_t)rx[0] | ((uint16_t)rx[1] << 8);
    pkt_len = (uint16_t)rx[2] | ((uint16_t)rx[3] << 8);
    if ((pkt_status & 0x01) && pkt_len >= 42 && pkt_len <= 1600)
        handle_frame(rx + 4, pkt_len);
    rx_offset = (uint16_t)((rx_offset + 4 + pkt_len + 3) & ~3u);
    if (rx_offset >= RX_SIZE)
        rx_offset = 0;
    outw(io_base + RTL_CAPR, (uint16_t)(rx_offset - 16));
}

static int arp_resolve(const uint8_t *ip, uint8_t *out_mac)
{
    int attempt, i;
    if (arp_lookup(ip, out_mac))
        return 1;
    for (attempt = 0; attempt < 3; attempt++) {
        arp_request_for(ip);
        for (i = 0; i < 4000000; i++) {
            net_poll_once();
            if (arp_lookup(ip, out_mac))
                return 1;
        }
    }
    return 0;
}

static int parse_ipv4(const char *text, uint8_t *ip)
{
    int part = 0;
    int value = 0;
    int digits = 0;
    while (*text) {
        char c = *text++;
        if (c >= '0' && c <= '9') {
            value = value * 10 + (c - '0');
            digits++;
            if (value > 255 || digits > 3)
                return 0;
        } else if (c == '.') {
            if (!digits || part >= 3)
                return 0;
            ip[part++] = (uint8_t)value;
            value = 0;
            digits = 0;
        } else {
            return 0;
        }
    }
    if (part != 3 || !digits)
        return 0;
    ip[3] = (uint8_t)value;
    return 1;
}

static void dns_send_query(const char *host, const uint8_t *dst_mac)
{
    uint8_t pkt[64];
    int pos = 12;
    int i, label;
    dns_id = (uint16_t)(0x4000 + (timer_ticks() & 0x3FFF));
    pkt[0] = (uint8_t)(dns_id >> 8);
    pkt[1] = (uint8_t)dns_id;
    put16(pkt + 2, 0x0100);
    put16(pkt + 4, 1);
    put16(pkt + 6, 0);
    put16(pkt + 8, 0);
    put16(pkt + 10, 0);
    while (*host && pos < 56) {
        label = 0;
        while (host[label] && host[label] != '.' && label < 63)
            label++;
        pkt[pos++] = (uint8_t)label;
        for (i = 0; i < label; i++)
            pkt[pos++] = (uint8_t)host[i];
        host += label;
        if (*host == '.')
            host++;
    }
    pkt[pos++] = 0;
    put16(pkt + pos, 1);
    put16(pkt + pos + 2, 1);
    pos += 4;
    udp_send(dst_mac, dns_server, dns_port, 53, pkt, pos);
}

int net_dns_resolve(const char *host, uint8_t *ip)
{
    uint8_t dst_mac[6];
    int attempt, i;
    if (parse_ipv4(host, ip)) {
        memcpy(dns_ips[0], ip, 4);
        dns_ip_count = 1;
        return 1;
    }
    if (!arp_resolve(dns_server, dst_mac)) {
        serial_write("net: DNS no ARP\n");
        return 0;
    }
    for (attempt = 0; attempt < 3; attempt++) {
        dns_reply = 0;
        dns_ip_count = 0;
        dns_send_query(host, dst_mac);
        for (i = 0; i < 6000000 && !dns_reply; i++)
            net_poll_once();
        if (dns_reply) {
            memcpy(ip, dns_reply_ip, 4);
            serial_write("net: DNS ");
            put_ip(ip);
            serial_putc('\n');
            return 1;
        }
    }
    serial_write("net: DNS timeout\n");
    return 0;
}

static int route_mac(const uint8_t *ip, uint8_t *out_mac)
{
    if (ip[0] == our_ip[0] && ip[1] == our_ip[1] && ip[2] == our_ip[2])
        return arp_resolve(ip, out_mac);
    return arp_resolve(gw_ip, out_mac);
}

static int tcp_connect(const uint8_t *ip, uint16_t port)
{
    uint8_t dst_mac[6];
    uint32_t iss;
    int attempt, i;

    if (!route_mac(ip, dst_mac))
        return 0;
    memcpy(tcp_peer_ip, ip, 4);
    memcpy(tcp_peer_mac, dst_mac, 6);
    tcp_peer_port = port;
    tcp_local_port = (uint16_t)(49152 + (timer_ticks() & 0x3FFF));
    iss = 0x12000000u + timer_ticks() * 2654435761u;
    tcp_snd_nxt = iss;
    tcp_rcv_nxt = 0;
    tcp_last_ack = 0;
    tcp_state = 1;
    tcp_rxlen = 0;
    tcp_fin = 0;

    for (attempt = 0; attempt < 3; attempt++) {
        tcp_send_segment(0x02, iss, 0, 0, 0);
        for (i = 0; i < 4000000 && tcp_state == 1; i++)
            net_poll_once();
        if (tcp_state == 2) {
            tcp_send_ack();
            return 1;
        }
    }
    serial_write("net: TCP connect timeout\n");
    return 0;
}

static int tcp_send_data(const uint8_t *data, int len)
{
    uint32_t start, target;
    int attempt, i;

    if (len > TCP_MSS)
        len = TCP_MSS;
    start = tcp_snd_nxt;
    target = start + (uint32_t)len;
    for (attempt = 0; attempt < 3; attempt++) {
        tcp_send_segment(0x18, start, tcp_rcv_nxt, data, len);
        tcp_snd_nxt = target;
        for (i = 0; i < 4000000 && tcp_last_ack < target; i++)
            net_poll_once();
        if (tcp_last_ack >= target)
            return 1;
    }
    serial_write("net: TCP send timeout\n");
    return 0;
}

static void append_text(char *dst, int *pos, int max, const char *text)
{
    while (*text && *pos < max - 1)
        dst[(*pos)++] = *text++;
    dst[*pos] = 0;
}

int net_http_get(const char *host, int port, const char *path,
                 char *out, int max)
{
    uint8_t ip[4];
    char req[384];
    int pos = 0;
    int i, idx, ok = 0, body, len;

    if (max < 1)
        return -1;
    out[0] = 0;
    if (!net_dns_resolve(host, ip))
        return -1;
    append_text(req, &pos, sizeof(req), "GET ");
    append_text(req, &pos, sizeof(req), path && path[0] ? path : "/");
    append_text(req, &pos, sizeof(req), " HTTP/1.0\r\nHost: ");
    append_text(req, &pos, sizeof(req), host);
    append_text(req, &pos, sizeof(req),
                "\r\nUser-Agent: matenOS/0.1\r\nConnection: close\r\n\r\n");

    for (idx = 0; idx < dns_ip_count; idx++) {
        memcpy(ip, dns_ips[idx], 4);
        serial_write("net: TCP try ");
        put_ip(ip);
        serial_putc(':');
        put_dec(port);
        serial_putc('\n');
        if (!tcp_connect(ip, (uint16_t)port)) {
            serial_write("net: TCP try failed\n");
            continue;
        }
        serial_write("net: TCP connected\n");
        if (!tcp_send_data((const uint8_t *)req, pos)) {
            tcp_state = 0;
            continue;
        }
        for (i = 0; i < 12000000 && !tcp_fin; i++)
            net_poll_once();
        serial_write("net: TCP rxlen=");
        put_dec(tcp_rxlen);
        serial_putc('\n');
        if (tcp_rxlen >= 12 && tcp_rxbuf[0] == 'H' &&
            tcp_rxbuf[1] == 'T' && tcp_rxbuf[2] == 'T' &&
            tcp_rxbuf[3] == 'P' && tcp_rxbuf[4] == '/') {
            ok = 1;
            break;
        }
        tcp_state = 0;
    }
    if (!ok)
        return -4;

    body = -1;
    for (i = 0; i + 3 < tcp_rxlen; i++) {
        if (tcp_rxbuf[i] == '\r' && tcp_rxbuf[i + 1] == '\n' &&
            tcp_rxbuf[i + 2] == '\r' && tcp_rxbuf[i + 3] == '\n') {
            body = i + 4;
            break;
        }
    }
    if (body < 0)
        body = 0;
    len = tcp_rxlen - body;
    if (len < 0)
        len = 0;
    if (len > max - 1)
        len = max - 1;
    memcpy(out, tcp_rxbuf + body, len);
    out[len] = 0;
    serial_write("net: HTTP status bytes=");
    put_dec(tcp_rxlen);
    serial_putc('\n');
    return len;
}

int net_init(void)
{
    uint8_t bus, dev, func;
    uint32_t bar, cmd;
    int i;

    ready = 0;
    memset(arp_cache, 0, sizeof(arp_cache));
    arp_next = 0;
    if (!pci_find(RTL8139_VENDOR, RTL8139_DEVICE, &bus, &dev, &func)) {
        serial_write("net: no RTL8139\n");
        return 0;
    }

    bar = pci_read32(bus, dev, func, 0x10);
    if (!(bar & 1)) {
        serial_write("net: RTL8139 BAR is MMIO, not IO\n");
        return 0;
    }
    io_base = (uint16_t)(bar & ~3u);

    cmd = pci_read32(bus, dev, func, 0x04);
    cmd |= 0x00000005u;
    pci_write32(bus, dev, func, 0x04, cmd);

    outb(io_base + RTL_CR, 0x10);
    for (i = 0; i < 100000 && (inb(io_base + RTL_CR) & 0x10); i++)
        ;

    for (i = 0; i < 6; i++)
        mac[i] = inb(io_base + RTL_IDR0 + i);

    outw(io_base + RTL_IMR, 0x0005);
    outw(io_base + RTL_ISR, 0xFFFF);
    outl(io_base + RTL_RBSTART, RX_PHYS);
    outl(io_base + RTL_TCR, 0x03000000u);
    outb(io_base + RTL_CONFIG1, 0x00);
    rx_clear();
    outb(io_base + RTL_CR, 0x0C);
    outl(io_base + RTL_RCR, 0x0000008Fu);

    serial_write("net: RTL8139 io=");
    put_hex8((uint8_t)(io_base >> 8));
    put_hex8((uint8_t)io_base);
    serial_write(" mac=");
    put_mac(mac);
    serial_putc('\n');

    ready = 1;
    return 1;
}

int net_arp_probe(void)
{
    uint8_t m[6];
    if (!ready)
        return 0;
    if (!arp_resolve(gw_ip, m)) {
        serial_write("net: no ARP reply\n");
        return 0;
    }
    return 1;
}

int net_ping_gateway(void)
{
    uint8_t m[6];
    int seq, i, ok = 0;

    if (!ready)
        return 0;
    if (!arp_resolve(gw_ip, m)) {
        serial_write("net: ping no ARP\n");
        return 0;
    }

    for (seq = 1; seq <= 3; seq++) {
        ping_reply = 0;
        icmp_send(m, gw_ip, (uint16_t)seq);
        for (i = 0; i < 5000000 && !ping_reply; i++)
            net_poll_once();
        if (ping_reply)
            ok++;
        else {
            serial_write("net: ping seq=");
            put_dec(seq);
            serial_write(" timeout\n");
        }
    }

    serial_write("net: ping ");
    put_dec(ok);
    serial_write("/3\n");
    return ok > 0;
}


int net_sntp_sync(void)
{
    uint8_t m[6];
    int attempt, i;

    if (!ready)
        return 0;
    if (!arp_resolve(gw_ip, m)) {
        serial_write("net: SNTP no ARP\n");
        return 0;
    }

    for (attempt = 0; attempt < 3; attempt++) {
        sntp_reply = 0;
        sntp_send();
        for (i = 0; i < 8000000 && !sntp_reply; i++)
            net_poll_once();
        if (sntp_reply)
            return 1;
    }
    serial_write("net: SNTP timeout\n");
    return 0;
}

uint32_t net_time_epoch(void)
{
    if (!sntp_valid)
        return 0;
    return sntp_epoch + (timer_ticks() - sntp_tick) / 100u;
}

int net_ready(void)
{
    return ready;
}

void net_get_mac(uint8_t *out)
{
    int i;
    for (i = 0; i < 6; i++)
        out[i] = mac[i];
}
