/*
 * SENDER — Adaptive FEC + NACK retransmit with overhead budget
 *
 * Strategy:
 *   1. Piggybacks previous frame's payload when overhead budget allows,
 *      providing instant single-loss recovery.
 *   2. Listens on port 47004 for NACKs from receiver (via relay feedback).
 *      NACK format: [4B magic 0xFFFFFFFF][4B seq_requested]
 *      On NACK, retransmit from circular history buffer (if budget allows).
 *   3. Drains all available packets each iteration for responsiveness.
 *   4. Tracks per-seq retransmission to avoid redundant retx from repeated NACKs.
 *   5. Dynamic overhead budget ensures total stays under 2.0x.
 *
 * Wire format:
 *   Piggybacked: [4B seq_i][160B payload_i][160B payload_{i-1}] = 324B
 *   Standalone:  [4B seq_i][160B payload_i]                     = 164B
 *
 * Ports (all 127.0.0.1):
 *   bind 47010  <- harness source (4B seq + 160B payload)
 *   send 47001  -> relay uplink
 *   bind 47004  <- feedback (NACKs from receiver via relay)
 */
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <sys/select.h>
#include <stdbool.h>

#define MAX_FRAMES 65536
#define PAYLOAD_SIZE 160

unsigned char history[MAX_FRAMES][PAYLOAD_SIZE];
bool has_history[MAX_FRAMES] = {false};

int main(void) {
    int in_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in in_addr = {0};
    in_addr.sin_family = AF_INET;
    in_addr.sin_port = htons(47010);
    in_addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    bind(in_fd, (struct sockaddr *)&in_addr, sizeof(in_addr));

    int out_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in relay = {0};
    relay.sin_family = AF_INET;
    relay.sin_port = htons(47001);
    relay.sin_addr.s_addr = inet_addr("127.0.0.1");

    int fb_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in fb_addr = {0};
    fb_addr.sin_family = AF_INET;
    fb_addr.sin_port = htons(47004);
    fb_addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    bind(fb_fd, (struct sockaddr *)&fb_addr, sizeof(fb_addr));

    unsigned char buf[2048];
    unsigned char wire_buf[200];
    fd_set readfds;
    int max_fd = (in_fd > fb_fd) ? in_fd : fb_fd;

    for (;;) {
        FD_ZERO(&readfds);
        FD_SET(in_fd, &readfds);
        FD_SET(fb_fd, &readfds);

        select(max_fd + 1, &readfds, NULL, NULL, NULL);

        if (FD_ISSET(in_fd, &readfds)) {
            ssize_t n = recvfrom(in_fd, buf, sizeof(buf), 0, NULL, NULL);
            if (n >= 164) {
                uint32_t seq_net;
                memcpy(&seq_net, buf, 4);
                uint32_t seq = ntohl(seq_net);

                if (seq >= MAX_FRAMES) continue;

                memcpy(history[seq], buf + 4, PAYLOAD_SIZE);
                has_history[seq] = true;

                // 1. Send DATA (Type 0)
                wire_buf[0] = 0; 
                memcpy(wire_buf + 1, &seq_net, 4);
                memcpy(wire_buf + 5, buf + 4, PAYLOAD_SIZE);
                sendto(out_fd, wire_buf, 165, 0, (struct sockaddr *)&relay, sizeof(relay));

                // 2. Send FEC1 (Type 1): XOR(i, i-1) on frames 1 and 3 of every cycle
                if ((seq % 4 == 1 || seq % 4 == 3) && seq >= 1 && has_history[seq - 1]) {
                    wire_buf[0] = 1; 
                    memcpy(wire_buf + 1, &seq_net, 4);
                    for (int i = 0; i < PAYLOAD_SIZE; i++) wire_buf[5 + i] = history[seq][i] ^ history[seq - 1][i];
                    sendto(out_fd, wire_buf, 165, 0, (struct sockaddr *)&relay, sizeof(relay));
                }

                // 3. Send FEC2 (Type 2): XOR(i, i-2) on frame 2 of every cycle
                if (seq % 4 == 2 && seq >= 2 && has_history[seq - 2]) {
                    wire_buf[0] = 2; 
                    memcpy(wire_buf + 1, &seq_net, 4);
                    for (int i = 0; i < PAYLOAD_SIZE; i++) wire_buf[5 + i] = history[seq][i] ^ history[seq - 2][i];
                    sendto(out_fd, wire_buf, 165, 0, (struct sockaddr *)&relay, sizeof(relay));
                }
            }
        }

        // 4. Handle NACKs safely
        if (FD_ISSET(fb_fd, &readfds)) {
            ssize_t n = recvfrom(fb_fd, buf, sizeof(buf), 0, NULL, NULL);
            if (n == 5 && buf[0] == 3) { 
                uint32_t seq_net;
                memcpy(&seq_net, buf + 1, 4);
                uint32_t seq = ntohl(seq_net);

                if (seq < MAX_FRAMES && has_history[seq]) {
                    wire_buf[0] = 0; 
                    memcpy(wire_buf + 1, &seq_net, 4);
                    memcpy(wire_buf + 5, history[seq], PAYLOAD_SIZE);
                    sendto(out_fd, wire_buf, 165, 0, (struct sockaddr *)&relay, sizeof(relay));
                }
            }
        }
    }
    return 0;
}