#!/usr/bin/env python3
"""
NAT64 Lab Auto-Tester (Fixed Version)

修复内容：
1. 不在脚本内部重建网络命名空间，避免正在运行的网关 AF_PACKET 绑定失效；
2. tcpdump 使用 -c 2 + ip 过滤器，避免被 IPv6 背景流量占满配额；
3. tcpdump -X 输出按“每个包的连续十六进制行拼接”解析，不会把单行 16 字节误判为完整包。

用法：
  终端 A：
    sudo ./scripts/cleanup_netns.sh 2>/dev/null
    sudo ./scripts/setup_netns.sh
    sudo ip netns exec ns_gateway ./nat64
  终端 B：
    sudo python3 scripts/test_nat64.py
"""
import re
import subprocess
import sys
import time

CLIENT_NS = "ns_client"
SERVER_NS = "ns_server"
TARGET_IPV6 = "64:ff9b::100.64.0.2"
EXPECT_SRC4 = "100.64.0.1"
EXPECT_DST4 = "100.64.0.2"


def run(cmd, timeout=10):
    return subprocess.run(cmd, shell=True, capture_output=True,
                          text=True, timeout=timeout)


def main():
    print("=" * 60)
    print("  NAT64 Lab Auto-Tester (Fixed Version)")
    print("=" * 60)

    # 1. 确认网关进程在跑
    ps = run("pgrep -af 'nat64' | grep -v test_nat64", timeout=5)
    if not ps.stdout.strip():
        print("[!] 警告：没有检测到 ./nat64 网关进程，请先在终端 A 启动：")
        print("    sudo ip netns exec ns_gateway ./nat64")
        sys.exit(2)

    # 2. 在服务器侧启动 tcpdump（-c 2 + ip 过滤）
    print("[*] Starting tcpdump on server side...")
    tcpdump_cmd = (f"sudo ip netns exec {SERVER_NS} "
                   f"tcpdump -i veth-server -n -X ip -c 2 2>/dev/null")
    tcpdump_proc = subprocess.Popen(tcpdump_cmd, shell=True,
                                    stdout=subprocess.PIPE,
                                    stderr=subprocess.DEVNULL, text=True)
    time.sleep(1)

    # 3. 从客户端 ping，带 -n -W 2 和超时
    print(f"[*] Pinging {TARGET_IPV6} from client...")
    try:
        ping = run(f"sudo ip netns exec {CLIENT_NS} "
                   f"ping6 -n -c 2 -W 2 {TARGET_IPV6}", timeout=8)
        if ping.stdout.strip():
            print(ping.stdout.strip())
    except subprocess.TimeoutExpired:
        print("[!] ping 超时，继续解析 tcpdump 输出")

    # 4. 收 tcpdump 输出
    try:
        out, _ = tcpdump_proc.communicate(timeout=5)
    except subprocess.TimeoutExpired:
        tcpdump_proc.kill()
        out, _ = tcpdump_proc.communicate()

    if not out or not out.strip():
        print("[-] FAILED: tcpdump 没有抓到任何包")
        sys.exit(1)

    print("\n===== tcpdump raw output =====")
    print(out)
    print("===== end raw =====\n")

    # 5. 解析：把每个包的连续十六进制行拼接
    packets = []
    cur = []
    for line in out.splitlines():
        m = re.match(r"\s*0x[0-9a-fA-F]+:\s+(.*)$", line)
        if m:
            rest = m.group(1)
            # tcpdump -X 每行 = 十六进制部分 + 两个以上空格 + ASCII 表示
            parts = re.split(r"\s{2,}", rest.strip())
            hex_part = parts[0].replace(" ", "").strip()
            hex_part = re.sub(r"[^0-9a-fA-F]", "", hex_part)
            if hex_part:
                cur.append(hex_part)
        else:
            if cur:
                packets.append(bytes.fromhex("".join(cur)))
                cur = []
    if cur:
        packets.append(bytes.fromhex("".join(cur)))

    if not packets:
        print("[-] FAILED: 无法从 tcpdump 输出中解析出十六进制报文")
        sys.exit(1)

    # 6. 找 IPv4 包（首字节 0x45）
    ipv4 = None
    for p in packets:
        if len(p) >= 20 and p[0] == 0x45:
            ipv4 = p
            break

    if ipv4 is None:
        print("[-] FAILED: 没有找到 IPv4 报文（首字节 0x45）")
        sys.exit(1)

    # 7. 解析 IPv4 头
    ver_ihl = ipv4[0]
    version = ver_ihl >> 4
    ihl = (ver_ihl & 0x0F) * 4
    ttl = ipv4[8]
    proto = ipv4[9]
    src = ".".join(str(b) for b in ipv4[12:16])
    dst = ".".join(str(b) for b in ipv4[16:20])
    total_len = (ipv4[2] << 8) | ipv4[3]

    print("[+] Captured IPv4 packet:")
    print(f"    Version       : {version}")
    print(f"    IHL           : {ihl} bytes")
    print(f"    Total Length  : {total_len}")
    print(f"    TTL           : {ttl}")
    print(f"    Protocol      : {proto}")
    print(f"    Source        : {src}")
    print(f"    Destination   : {dst}")
    print(f"    Raw hex       : {ipv4.hex()}")

    # 8. 判定
    ok = True
    if version != 4:
        print("[-] Version 不是 4"); ok = False
    if proto != 1:
        print(f"[-] Protocol 不是 1 (ICMP)，实际 {proto}"); ok = False
    if src != EXPECT_SRC4:
        print(f"[-] 源地址不是 {EXPECT_SRC4}，实际 {src}"); ok = False
    if dst != EXPECT_DST4:
        print(f"[-] 目的地址不是 {EXPECT_DST4}，实际 {dst}"); ok = False

    print()
    if ok:
        print("ALL TESTS PASSED")
        return 0
    else:
        print("TESTS FAILED")
        return 1


if __name__ == "__main__":
    sys.exit(main())
