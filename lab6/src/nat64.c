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

#define TUN_DEV "/dev/net/tun"
#define GATEWAY_IPV4 "100.64.0.1"
struct in6_addr g_client_ipv6;
uint32_t g_last_dst_ipv4 = 0;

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

    // 注意：不在这里调用 SIOCSIFFLAGS，因为 setup_netns.sh 已经用
    // `ip link set nat64 up` 把设备设为了 UP，且 WSL2 对 TUN 设备的
    // SIOCSIFFLAGS 支持不完整，会返回 EINVAL。

    return fd;
}

int ipv6_to_ipv4(const uint8_t *in_pkt, int in_len, uint8_t *out_pkt, int out_cap) {
    (void)in_len;
    struct ip6_hdr *ip6 = (struct ip6_hdr *)in_pkt;
    struct iphdr *ip4 = (struct iphdr *)out_pkt;

    char src6[INET6_ADDRSTRLEN], dst6[INET6_ADDRSTRLEN];
    inet_ntop(AF_INET6, &ip6->ip6_src, src6, sizeof(src6));
    inet_ntop(AF_INET6, &ip6->ip6_dst, dst6, sizeof(dst6));
    printf("\033[1;33m[NAT64 Outbound] IPv6: %s -> %s\033[0m\n", src6, dst6);
    fflush(stdout);

    // 过滤：只处理 64:ff9b::/96 前缀的报文
    // RFC 6052 well-known prefix: 00 64 ff 9b 00 00 00 00 00 00 00 00
    const uint8_t nat64_prefix[12] = {0x00,0x64,0xff,0x9b,0,0,0,0,0,0,0,0};
    if (memcmp(&ip6->ip6_dst.s6_addr[0], nat64_prefix, 12) != 0) {
        return -1; // 不是 NAT64 流量，跳过
    }

    // TODO 1: 提前保存字段
    uint8_t next_hdr = ip6->ip6_nxt;
    int payload_len = ntohs(ip6->ip6_plen);
    uint32_t dst_ipv4 = 0;
    memcpy(&dst_ipv4, &ip6->ip6_dst.s6_addr[12], 4);
    g_client_ipv6 = ip6->ip6_src;  // 必须在 memset 之前保存

    char dst4[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &dst_ipv4, dst4, sizeof(dst4));
    printf("\033[1;32m              => Target IPv4: %s\033[0m\n", dst4);
    fflush(stdout);

    memset(ip4, 0, sizeof(struct iphdr));

    // TODO 2: 构造 IPv4 头部
    ip4->version = 4;
    ip4->ihl = 5;
    ip4->ttl = 64;
    ip4->protocol = (next_hdr == 58) ? 1 : next_hdr;
    inet_pton(AF_INET, GATEWAY_IPV4, &ip4->saddr);
    ip4->daddr = dst_ipv4;
    g_last_dst_ipv4 = dst_ipv4;
    
    ip4->tot_len = htons(sizeof(struct iphdr) + payload_len);

    // TODO 3: 计算校验和
    ip4->check = ip_checksum(ip4, sizeof(struct iphdr));

    // TODO 4: 拷贝 Payload
    if ((size_t)out_cap < sizeof(struct iphdr) + payload_len) {
        printf("Error: Output buffer too small\n");
        return -1;
    }
    memcpy(out_pkt + sizeof(struct iphdr), in_pkt + sizeof(struct ip6_hdr), payload_len);

    // ICMPv6 type 映射到 ICMPv4 type
    if (next_hdr == 58 && payload_len >= 1) {
        uint8_t *icmp = out_pkt + sizeof(struct iphdr);
        if (icmp[0] == 128) icmp[0] = 8;   // echo request
        else if (icmp[0] == 129) icmp[0] = 0; // echo reply
    }

    // 如果是 ICMPv6 转 ICMPv4，需要重新计算 ICMP 校验和
    if (next_hdr == 58 && payload_len >= 8) {
        uint8_t *icmp = out_pkt + sizeof(struct iphdr);
        icmp[2] = 0;
        icmp[3] = 0;
        uint32_t sum = 0;
        for (int i = 0; i < payload_len; i += 2) {
            uint16_t word = (i + 1 < payload_len) ? (icmp[i] << 8 | icmp[i+1]) : (icmp[i] << 8);
            sum += word;
        }
        while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
        uint16_t cksum = ~sum;
        icmp[2] = cksum >> 8;
        icmp[3] = cksum & 0xFF;
    }

    return sizeof(struct iphdr) + payload_len;
}

int ipv4_to_ipv6(const uint8_t *in_pkt, int in_len, uint8_t *out_pkt, int out_cap) {
    (void)in_len;
    struct iphdr *ip4 = (struct iphdr *)in_pkt;
    struct ip6_hdr *ip6 = (struct ip6_hdr *)out_pkt;

    char src4[INET_ADDRSTRLEN], dst4[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &ip4->saddr, src4, sizeof(src4));
    inet_ntop(AF_INET, &ip4->daddr, dst4, sizeof(dst4));
    printf("\033[1;36m[NAT64 Inbound ] IPv4: %s -> %s\033[0m\n", src4, dst4);
    fflush(stdout);

    // TODO 5: 构造 IPv6 头部
    // 提示：必须先提前保存 protocol, ttl, ihl, tot_len, saddr，再 memset(ip6, 0, ...)
    // 否则 memset 会把还没读取的字段清零。
    // 需要设置 ip6_vfc, ip6_plen = tot_len - ihl*4, ip6_nxt, ip6_hlim 等字段。

    // TODO 6: 合成 IPv6 地址
    // 目的地址：内网客户端地址
    // 源地址：64:ff9b::前缀 + 公网服务器的 IPv4 地址（saddr）
    // 可以使用宏 CLIENT_IPV6（如果框架有定义），或通过全局变量 g_client_ipv6 动态获取。

    // TODO 7: 拷贝 Payload (必须使用 memmove)
    // 目标偏移：sizeof(struct ip6_hdr) = 40
    // 源偏移：ihl * 4（通常是 20）
    // 长度：tot_len - ihl*4
    // 注意：目标在源后方，必须用 memmove 处理重叠。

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

    uint8_t buffer[65536];
    struct pollfd fds[2];
    fds[0].fd = recv6_fd; fds[0].events = POLLIN;
    fds[1].fd = recv4_fd; fds[1].events = POLLIN;

    while (1) {
        int ret = poll(fds, 2, -1);
        if (ret < 0) { perror("poll"); break; }

        if (fds[0].revents & POLLIN) {
            int nread = read(recv6_fd, buffer, sizeof(buffer));
            if (nread >= 14) {
                uint8_t *ip_packet = buffer + 14;
                int ip_len = nread - 14;
                if ((ip_packet[0] >> 4) == 6) {
                    int nwrite = ipv6_to_ipv4(ip_packet, ip_len, ip_packet, sizeof(buffer) - 14);
                    if (nwrite > 0) {
                        struct sockaddr_in dest;
                        dest.sin_family = AF_INET;
                        memcpy(&dest.sin_addr, ip_packet + 16, 4);
                        sendto(send4_fd, ip_packet, nwrite, 0, (struct sockaddr *)&dest, sizeof(dest));
                    }
                }
            }
        }

        if (fds[1].revents & POLLIN) {
            int nread = read(recv4_fd, buffer, sizeof(buffer));
            if (nread >= 14) {
                uint8_t *ip_packet = buffer + 14;
                int ip_len = nread - 14;
                if ((ip_packet[0] >> 4) == 4) {
                    int nwrite = ipv4_to_ipv6(ip_packet, ip_len, ip_packet, sizeof(buffer) - 14);
                    if (nwrite > 0) {
                        uint8_t client_mac[6] = {0}, gw_mac[6] = {0};
                        FILE *fp = popen("ip -6 neigh show 2>/dev/null | awk '/veth-client/{print $5}'", "r");
                        if (fp) { char s[32]; if (fgets(s, sizeof(s), fp)) sscanf(s, "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx", &client_mac[0],&client_mac[1],&client_mac[2],&client_mac[3],&client_mac[4],&client_mac[5]); pclose(fp); }
                        fp = popen("ip link show veth-gw1 2>/dev/null | awk '/link\\/ether/{print $2}'", "r");
                        if (fp) { char s[32]; if (fgets(s, sizeof(s), fp)) sscanf(s, "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx", &gw_mac[0],&gw_mac[1],&gw_mac[2],&gw_mac[3],&gw_mac[4],&gw_mac[5]); pclose(fp); }

                        struct sockaddr_ll dest_ll;
                        memset(&dest_ll, 0, sizeof(dest_ll));
                        dest_ll.sll_family = AF_PACKET;
                        dest_ll.sll_ifindex = if_nametoindex("veth-gw1");
                        dest_ll.sll_halen = ETH_ALEN;
                        memcpy(dest_ll.sll_addr, client_mac, 6);

                        uint8_t eth_frame[65536];
                        memcpy(eth_frame, client_mac, 6);
                        memcpy(eth_frame + 6, gw_mac, 6);
                        eth_frame[12] = 0x86; eth_frame[13] = 0xDD;
                        memcpy(eth_frame + 14, ip_packet, nwrite);
                        sendto(send6_fd, eth_frame, nwrite + 14, 0, (struct sockaddr *)&dest_ll, sizeof(dest_ll));
                    }
                }
            }
        }
    }

    close(send6_fd); close(send4_fd); close(recv6_fd); close(recv4_fd);
    return 0;
}
