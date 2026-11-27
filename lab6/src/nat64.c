#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <net/if.h>
#include <poll.h>
#include <linux/if_tun.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip6.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <poll.h>
#include "nat64.h"
#include <netinet/if_ether.h>
#include <netpacket/packet.h>
#include <net/ethernet.h>
#include <errno.h>

#define TUN_DEV "/dev/net/tun"
#define GATEWAY_IPV4 "100.64.0.1"
struct in6_addr g_client_ipv6;
uint32_t g_last_dst_ipv4 = 0;
uint8_t g_client_mac[6] = {0};
uint8_t g_gw_mac[6] = {0};

// ========== 自己实现 ip_checksum ==========
uint16_t ip_checksum(void *data, int len) {
    uint32_t sum = 0;
    uint16_t *ptr = (uint16_t *)data;

    while (len > 1) {
        sum += *ptr++;
        len -= 2;
    }
    if (len > 0) {
        sum += *(uint8_t *)ptr;
    }

    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }

    return (uint16_t)(~sum);
}
// ==========================================

int tun_alloc(char *dev) {
    struct ifreq ifr;
    int fd, err;

    if ((fd = open(TUN_DEV, O_RDWR)) < 0) {
        perror("Opening /dev/net/tun");
        return fd;
    }

    memset(&ifr, 0, sizeof(ifr));
    ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
    if (*dev) {
        strncpy(ifr.ifr_name, dev, IFNAMSIZ - 1);
    }

    if ((err = ioctl(fd, TUNSETIFF, (void *)&ifr)) < 0) {
        perror("ioctl(TUNSETIFF)");
        close(fd);
        return err;
    }
    strncpy(dev, ifr.ifr_name, IFNAMSIZ - 1);
    dev[IFNAMSIZ - 1] = '\0';

    return fd;
}

int ipv6_to_ipv4(const uint8_t *in_pkt, int in_len, uint8_t *out_pkt, int out_cap) {
    (void)in_len; (void)out_cap;
    struct ip6_hdr *ip6 = (struct ip6_hdr *)in_pkt;
    struct iphdr *ip4 = (struct iphdr *)out_pkt;
    (void)ip4;

    char src6[INET6_ADDRSTRLEN], dst6[INET6_ADDRSTRLEN];
    inet_ntop(AF_INET6, &ip6->ip6_src, src6, sizeof(src6));
    inet_ntop(AF_INET6, &ip6->ip6_dst, dst6, sizeof(dst6));
    printf("\033[1;33m[NAT64 Outbound] IPv6: %s -> %s\033[0m\n", src6, dst6);
    fflush(stdout);

    const uint8_t nat64_prefix[12] = {0x00,0x64,0xff,0x9b,0,0,0,0,0,0,0,0};
    if (memcmp(&ip6->ip6_dst.s6_addr[0], nat64_prefix, 12) != 0) {
        return -1;
    }

    /* TODO 1: 在 memset 之前保存 next_hdr、payload_len、dst_ipv4 */
    /* TODO 2: 构造 IPv4 头部 */
    /* TODO 3: 计算 IPv4 首部校验和 */
    /* TODO 4: 拷贝 payload，注意长度越界检查 */

    return -1;
}

int ipv4_to_ipv6(const uint8_t *in_pkt, int in_len, uint8_t *out_pkt, int out_cap) {
    (void)in_len; (void)out_cap;
    struct iphdr *ip4 = (struct iphdr *)in_pkt;
    struct ip6_hdr *ip6 = (struct ip6_hdr *)out_pkt;
    (void)ip6;

    char src4[INET_ADDRSTRLEN], dst4[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &ip4->saddr, src4, sizeof(src4));
    inet_ntop(AF_INET, &ip4->daddr, dst4, sizeof(dst4));
    printf("\033[1;36m[NAT64 Inbound ] IPv4: %s -> %s\033[0m\n", src4, dst4);
    fflush(stdout);

    /* TODO 5: 构造 IPv6 头部 */
    /* TODO 6: 合成 IPv6 地址 */
    /* TODO 7: 拷贝 payload（必须用 memmove） */

    return -1;
}

int main() {
    printf("NAT64 gateway started (AF_PACKET dual-interface mode).\n");

    int recv6_fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_IPV6));
    if (recv6_fd < 0) { perror("socket(AF_PACKET, IPv6)"); return 1; }
    struct sockaddr_ll sll6;
    memset(&sll6, 0, sizeof(sll6));
    sll6.sll_family = AF_PACKET;
    sll6.sll_protocol = htons(ETH_P_IPV6);
    sll6.sll_ifindex = if_nametoindex("veth-gw1");
    if (sll6.sll_ifindex == 0) { perror("if_nametoindex(veth-gw1)"); close(recv6_fd); return 1; }
    if (bind(recv6_fd, (struct sockaddr *)&sll6, sizeof(sll6)) < 0) { perror("bind(veth-gw1)"); close(recv6_fd); return 1; }

    int recv4_fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_IP));
    if (recv4_fd < 0) { perror("socket(AF_PACKET, IPv4)"); close(recv6_fd); return 1; }
    struct sockaddr_ll sll4;
    memset(&sll4, 0, sizeof(sll4));
    sll4.sll_family = AF_PACKET;
    sll4.sll_protocol = htons(ETH_P_IP);
    sll4.sll_ifindex = if_nametoindex("veth-gw2");
    if (sll4.sll_ifindex == 0) { perror("if_nametoindex(veth-gw2)"); close(recv6_fd); close(recv4_fd); return 1; }
    if (bind(recv4_fd, (struct sockaddr *)&sll4, sizeof(sll4)) < 0) { perror("bind(veth-gw2)"); close(recv6_fd); close(recv4_fd); return 1; }

    int send4_fd = socket(AF_INET, SOCK_RAW, IPPROTO_RAW);
    if (send4_fd < 0) { perror("socket(AF_INET, SOCK_RAW)"); close(recv6_fd); close(recv4_fd); return 1; }
    int one4 = 1;
    if (setsockopt(send4_fd, IPPROTO_IP, IP_HDRINCL, &one4, sizeof(one4)) < 0) { perror("setsockopt(IP_HDRINCL)"); close(send4_fd); close(recv6_fd); close(recv4_fd); return 1; }

    int send6_fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_IPV6));
    if (send6_fd < 0) { perror("socket(AF_PACKET, IPv6)"); close(send4_fd); close(recv6_fd); close(recv4_fd); return 1; }

    /* 框架修复：send6_fd 必须 bind 到 veth-gw1，否则 AF_PACKET 发送静默丢帧 */
    {
        struct sockaddr_ll bll;
        memset(&bll, 0, sizeof(bll));
        bll.sll_family = AF_PACKET;
        bll.sll_protocol = htons(ETH_P_IPV6);
        bll.sll_ifindex = if_nametoindex("veth-gw1");
        if (bind(send6_fd, (struct sockaddr *)&bll, sizeof(bll)) < 0) {
            perror("bind send6_fd");
        }
    }

    uint8_t buffer[65536];
    struct pollfd fds[2];
    fds[0].fd = recv6_fd; fds[0].events = POLLIN;
    fds[1].fd = recv4_fd; fds[1].events = POLLIN;

    while (1) {
        int ret = poll(fds, 2, -1);
        if (ret < 0) { perror("poll"); break; }

        /* 出向：IPv6 -> IPv4 */
        if (fds[0].revents & POLLIN) {
            int nread = read(recv6_fd, buffer, sizeof(buffer));
            if (nread >= 14) {
                /* 框架修复：保存客户端 MAC（源）和网关 MAC（目的），供入向使用 */
                memcpy(g_gw_mac, buffer, 6);
                memcpy(g_client_mac, buffer + 6, 6);

                uint8_t *ip_packet = buffer + 14;
                int ip_len = nread - 14;
                if ((ip_packet[0] >> 4) == 6) {
                    int nwrite = ipv6_to_ipv4(ip_packet, ip_len, ip_packet, sizeof(buffer) - 14);
                    if (nwrite > 0) {
                        struct sockaddr_in dest;
                        memset(&dest, 0, sizeof(dest));
                        dest.sin_family = AF_INET;
                        memcpy(&dest.sin_addr, ip_packet + 16, 4);
                        sendto(send4_fd, ip_packet, nwrite, 0, (struct sockaddr *)&dest, sizeof(dest));
                    }
                }
            }
        }

        /* 入向：IPv4 -> IPv6 */
        if (fds[1].revents & POLLIN) {
            int nread = read(recv4_fd, buffer, sizeof(buffer));
            if (nread >= 14) {
                uint8_t *ip_packet = buffer + 14;
                int ip_len = nread - 14;
                if ((ip_packet[0] >> 4) == 4) {
                    int nwrite = ipv4_to_ipv6(ip_packet, ip_len, ip_packet, sizeof(buffer) - 14);
                    if (nwrite > 0) {
                        uint8_t client_mac[6], gw_mac[6];
                        memcpy(client_mac, g_client_mac, 6);
                        memcpy(gw_mac, g_gw_mac, 6);
                        if (client_mac[0] == 0 && client_mac[1] == 0 && client_mac[2] == 0) {
                            continue;
                        }

                        struct sockaddr_ll dest_ll;
                        memset(&dest_ll, 0, sizeof(dest_ll));
                        dest_ll.sll_family = AF_PACKET;
                        dest_ll.sll_protocol = htons(ETH_P_IPV6);
                        dest_ll.sll_ifindex = if_nametoindex("veth-gw1");
                        dest_ll.sll_halen = ETH_ALEN;
                        memcpy(dest_ll.sll_addr, client_mac, 6);

                        uint8_t eth_frame[65536];
                        memcpy(eth_frame, client_mac, 6);
                        memcpy(eth_frame + 6, gw_mac, 6);
                        eth_frame[12] = 0x86;
                        eth_frame[13] = 0xDD;
                        memcpy(eth_frame + 14, ip_packet, nwrite);

                        ssize_t sent = sendto(send6_fd, eth_frame, nwrite + 14, 0,
                                              (struct sockaddr *)&dest_ll, sizeof(dest_ll));
                        (void)sent;
                    }
                }
            }
        }
    }

    close(send6_fd); close(send4_fd); close(recv6_fd); close(recv4_fd);
    return 0;
}
