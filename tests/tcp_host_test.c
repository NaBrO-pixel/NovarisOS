/* tcp_host_test.c - kernel/tcp.c's loss recovery, on the host.
 *
 * The stack is compiled in whole (#include of the .c, so its static
 * receive path and checksum are reachable) against stubs for the layer
 * below: every segment it sends is recorded instead of transmitted, and
 * the test plays the peer by handing tcp_receive the segments a peer
 * would send.
 *
 * What it checks is NewReno's partial ACK (Milestone 115's fix). Four
 * segments go out; the first is "lost". Three duplicate ACKs make the
 * stack resend it - fast retransmit - and enter recovery. The peer then
 * acknowledges that first segment only: a partial ACK, which says the
 * next hole is the second segment, and the stack must resend *that*.
 * It used to resend the first again: cc_on_ack retransmitted before the
 * receive path had retired what the ACK covered, so snd_unacked and the
 * send ring's head still pointed at the segment just acknowledged, and
 * the real hole waited out the retransmission timer.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "../kernel/tcp.c"

/* --- the layer below, stubbed ------------------------------------------- */

#define LOCAL_IP 0x0A00020Fu    /* 10.0.2.15 */
#define PEER_IP  0x0A000202u    /* 10.0.2.2  */

static net_config_t config = { LOCAL_IP, 0xFFFFFF00u, PEER_IP, PEER_IP, 1 };
const net_config_t* net_config(void) { return &config; }
int net_is_local(uint32_t ip) { return ip == LOCAL_IP || (ip >> 24) == 127; }
uint32_t net_source_ip(uint32_t dest_ip) { (void)dest_ip; return LOCAL_IP; }
void net_poll(void) { }
void net_register_tcp(void (*fn)(uint32_t, uint32_t, const uint8_t*, uint32_t)) { (void)fn; }

static uint32_t now;
uint32_t pit_get_ticks(void) { return now; }

void kmemcpy(void* d, const void* s, size_t n) { memcpy(d, s, n); }
void kmemset(void* d, uint8_t v, size_t n) { memset(d, v, n); }

uint16_t net_checksum(const void* data, uint32_t len, uint32_t initial) {
    const uint8_t* p = (const uint8_t*)data;
    uint32_t sum = initial;
    while (len > 1) { sum += (uint32_t)((p[0] << 8) | p[1]); p += 2; len -= 2; }
    if (len) sum += (uint32_t)(p[0] << 8);
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

/* Every segment the stack sent: its sequence number, flags and length. */
static struct { uint32_t seq; uint8_t flags; uint32_t len; } sent[256];
static int nsent;

int net_send_ip(uint32_t dest_ip, uint8_t protocol, const uint8_t* payload, uint32_t len) {
    const tcp_header_t* th = (const tcp_header_t*)payload;
    (void)dest_ip; (void)protocol;
    if (nsent < 256) {
        sent[nsent].seq   = ntohl(th->seq);
        sent[nsent].flags = th->flags;
        sent[nsent].len   = len - (uint32_t)((th->data_offset >> 4) * 4);
        nsent++;
    }
    return 0;           /* sent - net_send_ip's success is 0 */
}

/* --- the peer ----------------------------------------------------------- */

static uint16_t local_port;

static void from_peer(uint32_t seq, uint32_t ack, uint8_t flags) {
    uint8_t seg[sizeof(tcp_header_t)];
    tcp_header_t* th = (tcp_header_t*)seg;
    memset(seg, 0, sizeof(seg));
    th->src_port    = htons(80);
    th->dest_port   = htons(local_port);
    th->seq         = htonl(seq);
    th->ack         = htonl(ack);
    th->data_offset = (sizeof(tcp_header_t) / 4) << 4;
    th->flags       = flags;
    th->window      = htons(65535);
    th->checksum    = htons(segment_checksum(PEER_IP, LOCAL_IP, seg, sizeof(seg)));
    tcp_receive(PEER_IP, LOCAL_IP, seg, sizeof(seg));
}

static int failures;
static void check(const char* what, int ok) {
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

int main(void) {
    static uint8_t data[4 * TCP_MSS];
    uint32_t iss, first, second;
    int h, before;

    printf("=== TCP loss recovery ===\n");
    for (unsigned i = 0; i < sizeof(data); i++) data[i] = (uint8_t)i;

    tcp_init();
    h = tcp_connect(PEER_IP, 80);
    check("a connection was opened", h >= 0 && nsent == 1 && (sent[0].flags & TCP_SYN));
    iss = sent[0].seq;
    local_port = tcp_local_port(h);

    from_peer(5000, iss + 1, TCP_SYN | TCP_ACK);
    check("the handshake completed", tcp_state(h) == TCP_ESTABLISHED);

    /* Four segments: the initial window is four. */
    nsent = 0;
    check("four segments were taken", tcp_send(h, data, sizeof(data)) == (int)sizeof(data));
    tcp_tick();
    first  = iss + 1;
    second = first + TCP_MSS;
    {
        int data_segs = 0;
        for (int i = 0; i < nsent; i++) if (sent[i].len) data_segs++;
        check("and sent", data_segs == 4 && sent[0].seq == first);
    }

    /* The first is lost: the peer acknowledges nothing past the SYN,
     * three times, once for each of the others arriving. */
    nsent = 0;
    from_peer(5001, first, TCP_ACK);
    from_peer(5001, first, TCP_ACK);
    from_peer(5001, first, TCP_ACK);
    check("three duplicate ACKs resent the first segment",
          nsent == 1 && sent[0].seq == first && sent[0].len == TCP_MSS);

    /* The resent first segment arrives; the second was lost too. The peer
     * acknowledges the first only - a partial ACK, short of everything that
     * was in flight when recovery began. The hole is now the second. */
    before = nsent;
    from_peer(5001, second, TCP_ACK);
    {
        int found_second = 0, resent_first = 0;
        for (int i = before; i < nsent; i++) {
            if (!sent[i].len) continue;
            if (sent[i].seq == second) found_second = 1;
            if (sent[i].seq == first)  resent_first = 1;
        }
        check("the partial ACK resent the next hole, the second segment", found_second);
        check("and not the first, which it had just acknowledged", !resent_first);
    }

    printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
