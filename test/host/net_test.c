// The network stack, sockets and all, with a peer that damages what it
// sends. See host.h.
//
// The peer is everything at 10.0.2.2: DHCP server, gateway, a host that
// answers ping, a UDP echo server and a TCP echo server (one connection at
// a time). In half of the cases the damage is of the kind checksums and
// lengths catch, and comes just before the intact packet: the stack must
// throw it away and everything must work. In the others the checksums are
// put right again, so the damage gets as far as it can.

#include <errno.h>
#include <host.h>
#include <kheap.h>
#include <kprintf.h>
#include <net.h>
#include <proc.h>
#include <sched.h>
#include <socket.h>
#include <string.h>
#include <time.h>
#include <vfs.h>

extern void (*const host_cmd_net)(int argc, char **argv);

#define OUR_IP     IP_ADDR(10, 0, 2, 15)
#define PEER_IP    IP_ADDR(10, 0, 2, 2)
#define ECHO_PORT  7
#define FRAME_ROOM 2048 // more than a frame can hold: a card might hand over one that long

static const uint8_t our_mac[ETH_ALEN] = {0x52, 0x54, 0, 0x12, 0x34, 0x56};
static const uint8_t peer_mac[ETH_ALEN] = {0x52, 0x55, 10, 0, 2, 2};

static struct rng rng;
static enum { INTACT, CAUGHT, CHECKSUMS_FIXED } how;

// ---------------------------------------------------------------------------
// The wire: frames from the peer wait until the card is polled
// ---------------------------------------------------------------------------

struct frame {
    struct frame *next;
    size_t len;
    uint8_t data[];
};

static struct frame *wire, **wire_end = &wire;
static unsigned wire_len;

static void put_on_wire(const uint8_t *data, size_t len) {
    if (wire_len == 200) return; // lost
    struct frame *f = host_alloc(sizeof *f + len);
    f->next = NULL;
    f->len = len;
    memcpy(f->data, data, len);
    *wire_end = f;
    wire_end = &f->next;
    wire_len++;
}

// Make the lengths and checksums of an IPv4 frame right, as far as its
// headers still make sense.
static void fix_checksums(uint8_t *f, size_t len) {
    uint8_t *ip = f + ETH_HLEN;
    if (len < ETH_HLEN + IP_HLEN || get16(f + 12) != ETH_TYPE_IPV4) return;
    size_t hlen = (size_t)(ip[0] & 0xf) * 4, total = len - ETH_HLEN;
    if (hlen < IP_HLEN || hlen > total) return;
    if (!one_in(&rng, 8)) put16(ip + 2, (uint16_t)total);
    put16(ip + 10, 0);
    put16(ip + 10, inet_checksum(ip, hlen, 0));
    uint8_t *p = ip + hlen;
    size_t n = total - hlen;
    uint32_t pseudo = pseudo_header_sum(get32(ip + 12), get32(ip + 16), ip[9], (uint16_t)n);
    if (ip[9] == IP_PROTO_UDP && n >= UDP_HLEN) {
        if (!one_in(&rng, 8)) put16(p + 4, (uint16_t)n);
        put16(p + 6, 0); // none
    } else if (ip[9] == IP_PROTO_TCP && n >= TCP_HLEN) {
        put16(p + 16, 0);
        put16(p + 16, inet_checksum(p, n, pseudo));
    } else if (ip[9] == IP_PROTO_ICMP && n >= 4) {
        put16(p + 2, 0);
        put16(p + 2, inet_checksum(p, n, 0));
    }
}

static void send_damaged(const uint8_t *frame, size_t len) {
    uint8_t f[FRAME_ROOM];
    memcpy(f, frame, len);
    if (how == CAUGHT) {
        // Cut short, or (where a checksum covers it) with one wrong bit.
        size_t from = get16(f + 12) == ETH_TYPE_IPV4 ? ETH_HLEN : len;
        if (from == len || one_in(&rng, 3)) len = below(&rng, len);
        else f[from + below(&rng, len - from)] ^= (uint8_t)(1u << below(&rng, 8));
        put_on_wire(f, len);
        return;
    }
    for (uint64_t n = 1 + below(&rng, 3); n; n--) {
        size_t from = one_in(&rng, 20) || len < ETH_HLEN ? 0 : ETH_HLEN;
        if (one_in(&rng, 4)) len = from + below(&rng, len - from + 1);
        else if (one_in(&rng, 10)) {
            size_t more = below(&rng, FRAME_ROOM - len); // longer, up to no good
            for (size_t i = 0; i < more; i++) f[len + i] = (uint8_t)rnd(&rng);
            len += more;
        } else {
            size_t head = len - from < 60 || one_in(&rng, 3) ? len - from : 60; // mostly the headers
            damage(&rng, f + from, head);
        }
    }
    fix_checksums(f, len);
    put_on_wire(f, len);
}

static void peer_send_frame(const uint8_t *frame, size_t len) {
    if (how != INTACT && one_in(&rng, 3)) send_damaged(frame, len);
    if (how == CHECKSUMS_FIXED && one_in(&rng, 10)) return; // lost
    put_on_wire(frame, len);
}

// ---------------------------------------------------------------------------
// The peer
// ---------------------------------------------------------------------------

static void peer_send_ip(uint32_t dst, uint8_t proto, const uint8_t *payload, size_t len) {
    uint8_t f[ETH_FRAME_MAX] = {0};
    uint8_t *ip = f + ETH_HLEN;
    CHECK(len <= ETH_MTU - IP_HLEN, "the peer sends too much");
    memcpy(f, our_mac, ETH_ALEN);
    memcpy(f + 6, peer_mac, ETH_ALEN);
    put16(f + 12, ETH_TYPE_IPV4);
    ip[0] = 0x45;
    put16(ip + 2, (uint16_t)(IP_HLEN + len));
    ip[8] = 64;
    ip[9] = proto;
    put32(ip + 12, PEER_IP);
    put32(ip + 16, dst);
    put16(ip + 10, inet_checksum(ip, IP_HLEN, 0));
    memcpy(ip + IP_HLEN, payload, len);
    peer_send_frame(f, ETH_HLEN + IP_HLEN + len);
}

static void peer_send_udp(uint32_t dst, uint16_t sport, uint16_t dport, const uint8_t *data, size_t len) {
    uint8_t u[ETH_MTU - IP_HLEN];
    put16(u, sport);
    put16(u + 2, dport);
    put16(u + 4, (uint16_t)(UDP_HLEN + len));
    put16(u + 6, 0);
    memcpy(u + UDP_HLEN, data, len);
    uint16_t sum = inet_checksum(u, UDP_HLEN + len, pseudo_header_sum(PEER_IP, dst, IP_PROTO_UDP, (uint16_t)(UDP_HLEN + len)));
    put16(u + 6, sum ? sum : 0xffff);
    peer_send_ip(dst, IP_PROTO_UDP, u, UDP_HLEN + len);
}

static void peer_dhcp(const uint8_t *m, size_t len) {
    CHECK(len >= 300 && m[0] == 1 && get32(m + 236) == 0x63825363 && m[240] == 53, "a bad DHCP message");
    uint8_t r[300] = {2, 1, 6};
    memcpy(r + 4, m + 4, 4); // xid
    put32(r + 16, OUR_IP);
    memcpy(r + 28, m + 28, ETH_ALEN);
    put32(r + 236, 0x63825363);
    uint8_t *o = r + 240;
    *o++ = 53, *o++ = 1, *o++ = m[242] == 1 ? 2 : 5; // OFFER for a DISCOVER, else ACK
    static const struct {
        uint8_t code;
        uint32_t value;
    } options[] = {{54, PEER_IP}, {1, 0xffffff00}, {3, PEER_IP}, {6, PEER_IP}, {51, 40}};
    for (size_t i = 0; i < sizeof options / sizeof options[0]; i++, o += 4) {
        *o++ = options[i].code, *o++ = 4;
        put32(o, options[i].value);
    }
    *o++ = 255;
    peer_send_udp(IP_BROADCAST, 67, 68, r, sizeof r);
}

static struct {
    bool open;
    uint16_t port; // the other end's
    uint32_t seq, ack;
} conn;

static void peer_send_tcp(uint8_t flags, const uint8_t *data, size_t len) {
    static const uint8_t options[] = {1, 3, 3, 7, 2, 4, 1460 >> 8, 1460 & 0xff, 4, 2, 0, 0}; // NOP, scale, MSS, SACK
    uint8_t s[TCP_HLEN + sizeof options + 1460] = {0};
    size_t hlen = TCP_HLEN + (flags & 0x02 ? sizeof options : 0);
    bool cut = how == CHECKSUMS_FIXED && (flags & 0x02) && one_in(&rng, 4); // a header that ends in its MSS option
    if (cut) hlen = TCP_HLEN + 4;
    put16(s, ECHO_PORT);
    put16(s + 2, conn.port);
    put32(s + 4, conn.seq);
    put32(s + 8, conn.ack);
    s[12] = (uint8_t)(hlen / 4 << 4);
    s[13] = flags;
    put16(s + 14, one_in(&rng, 4) ? 300 : 8000);
    if (flags & 0x02) memcpy(s + TCP_HLEN, cut ? (uint8_t[4]){1, 1, 2, 4} : options, hlen - TCP_HLEN);
    if (len) memcpy(s + hlen, data, len);
    put16(s + 16, inet_checksum(s, hlen + len, pseudo_header_sum(PEER_IP, OUR_IP, IP_PROTO_TCP, (uint16_t)(hlen + len))));
    peer_send_ip(OUR_IP, IP_PROTO_TCP, s, hlen + len);
    conn.seq += (uint32_t)len + (flags & 0x03 ? 1 : 0); // a SYN and a FIN count as a byte
}

static void peer_tcp(const uint8_t *s, size_t len) {
    size_t hlen = (size_t)(s[12] >> 4) * 4;
    CHECK(len >= TCP_HLEN && hlen >= TCP_HLEN && hlen <= len, "a bad TCP segment");
    uint8_t flags = s[13];
    if (get16(s + 2) != ECHO_PORT) return;
    if (flags & 0x04) { // RST
        conn.open = false;
        return;
    }
    if (flags & 0x02) { // SYN
        conn.open = true;
        conn.port = get16(s);
        conn.seq = (uint32_t)rnd(&rng);
        conn.ack = get32(s + 4) + 1;
        peer_send_tcp(0x12, NULL, 0);
        return;
    }
    if (!conn.open || get16(s) != conn.port) return;
    size_t dlen = len - hlen;
    if (dlen == 0 && !(flags & 0x01)) return;
    if (get32(s + 4) != conn.ack) { // had it already
        peer_send_tcp(0x10, NULL, 0);
        return;
    }
    conn.ack += (uint32_t)dlen;
    if (dlen) peer_send_tcp(0x18, s + hlen, dlen);
    if (!(flags & 0x01)) return;
    conn.ack++;
    peer_send_tcp(0x11, NULL, 0);
}

// A frame from the kernel, for the peer to answer.
static bool card_transmit(struct netif *nif, const void *frame, size_t len) {
    CHECK(len >= ETH_HLEN && len <= ETH_FRAME_MAX, "a frame of %zu bytes goes out", len);
    uint8_t *f = kmalloc(len); // read every byte of it, and nothing past it
    memcpy(f, frame, len);
    const uint8_t *ip = f + ETH_HLEN;
    if (get16(f + 12) == ETH_TYPE_ARP) {
        CHECK(len == ETH_HLEN + 28, "a bad ARP packet");
        if (get16(ip + 6) == 1 && get32(ip + 24) == PEER_IP) {
            uint8_t reply[60] = {0};
            memcpy(reply, our_mac, ETH_ALEN);
            memcpy(reply + 6, peer_mac, ETH_ALEN);
            memcpy(reply + 12, f + 12, 8); // the types and lengths
            put16(reply + 20, 2);
            memcpy(reply + 22, peer_mac, ETH_ALEN);
            put32(reply + 28, PEER_IP);
            memcpy(reply + 32, ip + 8, 10);
            // Too short to be one, if it is cut: the padding doesn't count.
            peer_send_frame(reply, how == CAUGHT ? ETH_HLEN + 28 : sizeof reply);
        }
    } else {
        CHECK(get16(f + 12) == ETH_TYPE_IPV4 && len >= ETH_HLEN + IP_HLEN && get16(ip + 2) == len - ETH_HLEN &&
                  inet_checksum(ip, IP_HLEN, 0) == 0,
              "a bad IPv4 packet goes out");
        const uint8_t *p = ip + IP_HLEN;
        size_t n = len - ETH_HLEN - IP_HLEN;
        uint32_t dst = get32(ip + 16);
        if (ip[9] == IP_PROTO_UDP && get16(p + 2) == 67) peer_dhcp(p + UDP_HLEN, n - UDP_HLEN);
        else if (dst == PEER_IP && ip[9] == IP_PROTO_TCP) peer_tcp(p, n);
        else if (dst == PEER_IP && ip[9] == IP_PROTO_UDP && get16(p + 2) == ECHO_PORT)
            peer_send_udp(get32(ip + 12), ECHO_PORT, get16(p), p + UDP_HLEN, n - UDP_HLEN);
        else if (dst == PEER_IP && ip[9] == IP_PROTO_UDP) { // port unreachable
            uint8_t m[8 + IP_HLEN + 8] = {3, 3};
            memcpy(m + 8, ip, IP_HLEN + 8);
            put16(m + 2, inet_checksum(m, sizeof m, 0));
            peer_send_ip(OUR_IP, IP_PROTO_ICMP, m, sizeof m);
        } else if (dst == PEER_IP && ip[9] == IP_PROTO_ICMP && p[0] == 8) {
            uint8_t m[ETH_MTU - IP_HLEN];
            memcpy(m, p, n);
            m[0] = 0;
            put16(m + 2, 0);
            put16(m + 2, inet_checksum(m, n, 0));
            peer_send_ip(OUR_IP, IP_PROTO_ICMP, m, n);
        }
    }
    kfree(f);
    return true;
}

static void card_poll(struct netif *nif) {
    if (how == CHECKSUMS_FIXED && one_in(&rng, 20)) { // a ping, for the kernel to answer
        uint8_t m[64] = {8};
        put16(m + 2, inet_checksum(m, sizeof m, 0));
        peer_send_ip(OUR_IP, IP_PROTO_ICMP, m, sizeof m);
    }
    for (unsigned n = wire_len; n; n--) { // not the answers to these
        struct frame *f = wire;
        wire = f->next;
        if (wire == NULL) wire_end = &wire;
        wire_len--;
        uint8_t *exact = kmalloc(f->len); // NULL for 0 bytes
        if (f->len) memcpy(exact, f->data, f->len);
        net_receive(nif, exact, f->len);
        kfree(exact);
        host_free(f);
    }
}

static bool card_link(struct netif *nif, unsigned *mbps, bool *full_duplex) {
    *mbps = 1000;
    *full_duplex = true;
    return true;
}

static const struct netif_ops card_ops = {.transmit = card_transmit, .poll = card_poll, .link = card_link};
static struct netif card = {.ops = &card_ops, .desc = "the test's", .polled = true};

// ---------------------------------------------------------------------------
// A program using the network
// ---------------------------------------------------------------------------

static int64_t open_socket(int64_t type, int64_t proto, uint16_t port) {
    int64_t fd = sys_socket(AF_INET, type, proto);
    CHECK(fd >= 0, "socket: %s", strerror((int)fd));
    struct timeval tv = {.tv_sec = how == CHECKSUMS_FIXED ? 1 : 20};
    CHECK(sys_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (uint64_t)&tv, sizeof tv) == 0, "setsockopt");
    CHECK(sys_setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (uint64_t)&tv, sizeof tv) == 0, "setsockopt");
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr = htonl(PEER_IP)};
    int64_t err = sys_connect(fd, (uint64_t)&to, sizeof to);
    CHECK(err == 0 || how == CHECKSUMS_FIXED, "connect: %s", strerror((int)err));
    return fd;
}

static void close_socket(int64_t fd) {
    vfs_close(process_current()->fds[fd]);
    process_current()->fds[fd] = -1;
}

// Send `len` bytes to an echo server and take them back.
static void echo(int64_t fd, size_t len, bool ping) {
    uint8_t *out = kmalloc(len), *in = kmalloc(len);
    for (size_t i = 0; i < len; i++) out[i] = (uint8_t)rnd(&rng);
    if (ping) memcpy(out, (uint8_t[8]){8}, 8);
    int64_t n = sys_sendto(fd, (uint64_t)out, len, 0, 0, 0);
    CHECK(n == (int64_t)len || how == CHECKSUMS_FIXED, "sending %zu bytes gives %lld", len, (long long)n);
    size_t got = 0;
    while (got < len) {
        struct sockaddr_in from;
        uint32_t from_len = sizeof from;
        n = sys_recvfrom(fd, (uint64_t)(in + got), len - got, 0, (uint64_t)&from, (uint64_t)&from_len);
        CHECK(n <= (int64_t)(len - got) && n >= -EHOSTUNREACH, "recvfrom gives %lld", (long long)n);
        if (n <= 0) break;
        got += (size_t)n;
    }
    if (how != CHECKSUMS_FIXED) {
        size_t skip = ping ? 8 : 0; // the header is the kernel's
        CHECK(got == len, "%zu of %zu bytes came back: %s", got, len, strerror((int)n));
        CHECK(memcmp(in + skip, out + skip, len - skip) == 0, "%zu bytes came back wrong", len);
    }
    kfree(in);
    kfree(out);
}

static void session(uint64_t number) {
    rng.state = number;
    how = number == 0 ? INTACT : number % 2 ? CAUGHT : CHECKSUMS_FIXED;
    memcpy(card.mac, our_mac, ETH_ALEN);
    char line[200];
    vfs_init();
    CHECK(net_register(&card), "net_register");
    bool up = net_start(line, sizeof line);
    CHECK(up || how == CHECKSUMS_FIXED, "%s", line);
    if (how == CHECKSUMS_FIXED) { // from here on, whatever address the damaged replies gave
        card.ip = OUR_IP;
        card.netmask = 0xffffff00;
        card.gateway = PEER_IP;
    }
    CHECK(card.ip == OUR_IP && card.netmask == 0xffffff00 && card.gateway == PEER_IP, "%s", line);

    int64_t tcp = open_socket(SOCK_STREAM, 0, ECHO_PORT);
    int64_t udp = open_socket(SOCK_DGRAM, 0, ECHO_PORT);
    int64_t ping = open_socket(SOCK_DGRAM, IP_PROTO_ICMP, 0);
    int64_t refused = open_socket(SOCK_DGRAM, 0, 9);
    for (int i = 0; i < 4; i++) {
        echo(tcp, 1 + below(&rng, 5000), false);
        echo(udp, 1 + below(&rng, 1400), false);
        echo(ping, 8 + below(&rng, 1400), true);
        uint8_t byte = 0;
        sys_sendto(refused, (uint64_t)&byte, 1, 0, 0, 0);
        int64_t err = sys_recvfrom(refused, (uint64_t)&byte, 1, 0, 0, 0);
        CHECK(err == -ECONNREFUSED || how == CHECKSUMS_FIXED, "a closed port gives %lld", (long long)err);
    }
    host_cmd_net(1, (char *[]){"net"});

    // Past half of the 40-second lease, for a renewal, with every timer.
    for (int i = 0; i < 300; i++) thread_sleep(100);
    CHECK(card.dhcp == DHCP_BOUND || how == CHECKSUMS_FIXED, "the lease was not renewed");
    close_socket(tcp);
    close_socket(udp);
    close_socket(ping);
    close_socket(refused);
    for (int i = 0; i < 100; i++) thread_sleep(100);
    if (how == CHECKSUMS_FIXED) return;
    struct vfs_stat st;
    CHECK(vfs_stat("/etc/resolv.conf", &st) == 0 && st.size == strlen("nameserver 10.0.2.2\n"), "/etc/resolv.conf");
    for (uint32_t port = 1; port < 65536; port++)
        CHECK(!tcp_port_in_use((uint16_t)port), "the connection from port %u is still there", port);
}

bool test_net(unsigned first, unsigned count) { return host_cases("damaged packets", first, count, session); }
