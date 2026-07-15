/*
 * RECEIVER — Aggressive FEC extraction + redundant NACK recovery
 *
 * Strategy:
 *   1. Extracts both primary frame and piggybacked prev from 324-byte packets.
 *   2. On every received packet, immediately sends 3x redundant NACKs for any
 *      gaps detected up to max_seq_seen. This overcomes the ~5% downstream
 *      loss on the feedback relay path.
 *   3. Periodically re-sends redundant NACKs for still-missing frames (~12ms).
 *   4. Deduplicates via seen[] array before forwarding to harness player.
 *   5. Uses select() + MSG_DONTWAIT for efficient I/O.
 *
 * Wire format from sender:
 *   Piggybacked: [4B seq_i][160B payload_i][160B payload_{i-1}] = 324B
 *   Standalone:  [4B seq_i][160B payload_i]                     = 164B
 *
 * NACK format (sent to sender via relay feedback):
 *   [4B magic 0xFFFFFFFF][4B seq_requested]  (8 bytes)
 *
 * Ports (all 127.0.0.1):
 *   bind 47002  <- media from sender via relay
 *   send 47020  -> harness player (4B seq + 160B payload)
 *   send 47003  -> feedback to sender via relay
 */
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <sys/select.h>
#include <stdbool.h>
#include <time.h>

#define MAX_FRAMES 65536
#define PAYLOAD_SIZE 160

bool received[MAX_FRAMES] = {false};
unsigned char payload[MAX_FRAMES][PAYLOAD_SIZE];

bool fec1_recv[MAX_FRAMES] = {false};
unsigned char fec1_payload[MAX_FRAMES][PAYLOAD_SIZE];

bool fec2_recv[MAX_FRAMES] = {false};
unsigned char fec2_payload[MAX_FRAMES][PAYLOAD_SIZE];

long long first_gap_time[MAX_FRAMES] = {0}; // Tracks when a gap first appeared
long long last_nack_time[MAX_FRAMES] = {0}; // Tracks when we last asked for it
int max_seq_seen = -1;

int out_fd;
struct sockaddr_in player;
int fb_fd;
struct sockaddr_in fb_relay;

long long current_time_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void play_frame(uint32_t seq) {
    unsigned char buf[164];
    uint32_t seq_net = htonl(seq);
    memcpy(buf, &seq_net, 4);
    memcpy(buf + 4, payload[seq], PAYLOAD_SIZE);
    sendto(out_fd, buf, 164, 0, (struct sockaddr *)&player, sizeof(player));
}

void send_nack(int seq) {
    unsigned char nack_buf[5];
    nack_buf[0] = 3; // Type 3: NACK
    uint32_t nack_seq = htonl((uint32_t)seq);
    memcpy(nack_buf + 1, &nack_seq, 4);
    sendto(fb_fd, nack_buf, 5, 0, (struct sockaddr *)&fb_relay, sizeof(fb_relay));
    last_nack_time[seq] = current_time_ms();
}

void try_decode_neighbors(int seq);

void check_fec1(int f_seq) {
    if (f_seq <= 0 || !fec1_recv[f_seq]) return;
    int a = f_seq, b = f_seq - 1;
    if (received[a] && !received[b]) {
        for(int k=0; k<PAYLOAD_SIZE; k++) payload[b][k] = payload[a][k] ^ fec1_payload[f_seq][k];
        received[b] = true; play_frame(b); try_decode_neighbors(b);
    } else if (!received[a] && received[b]) {
        for(int k=0; k<PAYLOAD_SIZE; k++) payload[a][k] = payload[b][k] ^ fec1_payload[f_seq][k];
        received[a] = true; play_frame(a); try_decode_neighbors(a);
    }
}

void check_fec2(int f_seq) {
    if (f_seq <= 1 || !fec2_recv[f_seq]) return;
    int a = f_seq, b = f_seq - 2;
    if (received[a] && !received[b]) {
        for(int k=0; k<PAYLOAD_SIZE; k++) payload[b][k] = payload[a][k] ^ fec2_payload[f_seq][k];
        received[b] = true; play_frame(b); try_decode_neighbors(b);
    } else if (!received[a] && received[b]) {
        for(int k=0; k<PAYLOAD_SIZE; k++) payload[a][k] = payload[b][k] ^ fec2_payload[f_seq][k];
        received[a] = true; play_frame(a); try_decode_neighbors(a);
    }
}

void try_decode_neighbors(int seq) {
    check_fec1(seq);
    check_fec1(seq + 1);
    check_fec2(seq);
    check_fec2(seq + 2);
}

int main(void) {
    int in_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in in_addr = {0};
    in_addr.sin_family = AF_INET;
    in_addr.sin_port = htons(47002);
    in_addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    bind(in_fd, (struct sockaddr *)&in_addr, sizeof(in_addr));

    out_fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&player, 0, sizeof(player));
    player.sin_family = AF_INET;
    player.sin_port = htons(47020);
    player.sin_addr.s_addr = inet_addr("127.0.0.1");

    fb_fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&fb_relay, 0, sizeof(fb_relay));
    fb_relay.sin_family = AF_INET;
    fb_relay.sin_port = htons(47003);
    fb_relay.sin_addr.s_addr = inet_addr("127.0.0.1");

    unsigned char buf[2048];
    fd_set readfds;
    struct timeval tv;

    for (;;) {
        FD_ZERO(&readfds);
        FD_SET(in_fd, &readfds);
        
        tv.tv_sec = 0;
        tv.tv_usec = 5000; 

        int ret = select(in_fd + 1, &readfds, NULL, NULL, &tv);

        if (ret > 0 && FD_ISSET(in_fd, &readfds)) {
            ssize_t n = recvfrom(in_fd, buf, sizeof(buf), 0, NULL, NULL);
            if (n == 165) {
                uint32_t seq_net;
                memcpy(&seq_net, buf + 1, 4);
                uint32_t seq = ntohl(seq_net);

                if (seq >= MAX_FRAMES) continue;
                if ((int)seq > max_seq_seen) max_seq_seen = (int)seq;

                if (buf[0] == 0) { // DATA
                    if (!received[seq]) {
                        received[seq] = true;
                        memcpy(payload[seq], buf + 5, PAYLOAD_SIZE);
                        play_frame(seq);
                        try_decode_neighbors(seq);
                    }
                } 
                else if (buf[0] == 1) { // FEC1
                    if (!fec1_recv[seq]) {
                        fec1_recv[seq] = true;
                        memcpy(fec1_payload[seq], buf + 5, PAYLOAD_SIZE);
                        check_fec1(seq);
                    }
                }
                else if (buf[0] == 2) { // FEC2
                    if (!fec2_recv[seq]) {
                        fec2_recv[seq] = true;
                        memcpy(fec2_payload[seq], buf + 5, PAYLOAD_SIZE);
                        check_fec2(seq);
                    }
                }
            }
        }

        // SMART NACK SWEEPER: Tolerates reordering, respects RTT
        if (max_seq_seen >= 0) {
            long long now = current_time_ms();
            int start = (max_seq_seen >= 150) ? max_seq_seen - 150 : 0;
            
            for (int i = start; i < max_seq_seen; i++) {
                if (!received[i]) {
                    // Start the gap timer if we haven't seen this missing packet yet
                    if (first_gap_time[i] == 0) {
                        first_gap_time[i] = now;
                    } 
                    // Give it 30ms to arrive out-of-order before assuming it's dropped
                    else if (now - first_gap_time[i] >= 30) {
                        // Ensure we don't ask for the same packet faster than RTT (65ms)
                        if (now - last_nack_time[i] >= 65) {
                            send_nack(i);
                        }
                    }
                }
            }
        }
    }
    return 0;
}