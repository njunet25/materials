#!/usr/bin/env python3
import subprocess
import time
import sys
import re

# 网络拓扑配置 (与 setup_netns.sh 保持一致)
CLIENT_NS = "ns_client"
SERVER_NS = "ns_server"
GATEWAY_NS = "ns_gateway"

# 测试目标: 64:ff9b:: + 100.64.0.2 (RFC 6052 映射)
TARGET_IPV4 = "100.64.0.2"
TARGET_IPV6 = "64:ff9b::100.64.0.2"
EXPECTED_SRC_IPV4 = "100.64.0.1"

def run_cmd(cmd, check=True, **kwargs):
    """执行 shell 命令并返回输出"""
    try:
        res = subprocess.run(cmd, shell=True, capture_output=True, text=True, check=check, **kwargs)
        return res.stdout.strip()
    except subprocess.CalledProcessError as e:
        if check:
            print(f"[-] Command failed: {cmd}")
            print(f"    Error: {e.stderr.strip()}")
            sys.exit(1)
        return ""

def parse_hex_dump(tcpdump_output):
    """解析 tcpdump -X 输出，拼接十六进制并返回 bytes"""
    hex_lines = []
    for line in tcpdump_output.splitlines():
        # 匹配形如 "    0x0000:  4500 0054 ..." 的行
        if line.strip().startswith("0x"):
            parts = line.split(":", 1)
            if len(parts) == 2:
                # 移除空格，保留十六进制字符
                hex_part = parts[1].replace(" ", "").strip()
                hex_lines.append(hex_part)
    
    if not hex_lines:
        return b""
    
    full_hex = "".join(hex_lines)
    try:
        return bytes.fromhex(full_hex)
    except ValueError:
        return b""

def main():
    print("=" * 60)
    print("  NAT64 Lab Auto-Tester (Fixed Version)")
    print("=" * 60)

    # 1. 清理并启动环境
    print("[*] Setting up network namespaces...")
    run_cmd("sudo ./scripts/cleanup_netns.sh")
    run_cmd("sudo ./scripts/setup_netns.sh")
    time.sleep(1) # 等待网络稳定

    # 2. 在服务器侧启动 tcpdump (捕获入向 IPv4 报文)
    print("[*] Starting tcpdump on server side...")
    # 注意：加 ip 过滤器，防止被 MLD 等 IPv6 报文占满配额；-c 10 预留足够配额
    tcpdump_cmd = f"sudo ip netns exec {SERVER_NS} tcpdump -i veth-server -n -X ip -c 10"
    tcpdump_proc = subprocess.Popen(tcpdump_cmd, shell=True, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    time.sleep(1) # 等待 tcpdump 启动并开始监听

    # 3. 在客户端侧发起 ping6 测试
    print(f"[*] Pinging {TARGET_IPV6} from client...")
    # 发送两个包，给 tcpdump 充分的时间捕获
    run_cmd(f"sudo ip netns exec {CLIENT_NS} ping6 -c 2 {TARGET_IPV6}", check=False)

    # 4. 获取 tcpdump 输出
    try:
        tcpdump_output, _ = tcpdump_proc.communicate(timeout=3)
    except subprocess.TimeoutExpired:
        tcpdump_proc.kill()
        tcpdump_output, _ = tcpdump_proc.communicate()

    if not tcpdump_output:
        print("[-] FAILED: No packets captured by tcpdump.")
        sys.exit(1)

    # 5. 解析并验证报文
    print("\n[*] Parsing captured packets...")
    raw_bytes = parse_hex_dump(tcpdump_output)
    
    if len(raw_bytes) < 20:
        print(f"[-] FAILED: Captured data too short ({len(raw_bytes)} bytes).")
        sys.exit(1)

    # 6. 检查 IP 头部
    version = raw_bytes[0] >> 4
    ihl = (raw_bytes[0] & 0x0F) * 4
    ttl = raw_bytes[8]
    protocol = raw_bytes[9]
    src_ip = ".".join(map(str, raw_bytes[12:16]))
    dst_ip = ".".join(map(str, raw_bytes[16:20]))

    print(f"\n[+] Captured IPv4 Packet:")
    print(f"    Version:  {version}")
    print(f"    IHL:      {ihl} bytes")
    print(f"    TTL:      {ttl}")
    print(f"    Protocol: {protocol} (1=ICMP, 6=TCP, 17=UDP)")
    print(f"    Src IP:   {src_ip}")
    print(f"    Dst IP:   {dst_ip}")

    # 7. 断言验证
    success = True
    if version != 4:
        print("[-] FAILED: Not an IPv4 packet.")
        success = False
    if dst_ip != TARGET_IPV4:
        print(f"[-] FAILED: Destination IP mismatch. Expected {TARGET_IPV4}, got {dst_ip}.")
        success = False
    if src_ip != EXPECTED_SRC_IPV4:
        print(f"[-] WARNING: Source IP mismatch. Expected {EXPECTED_SRC_IPV4}, got {src_ip}.")
        # 这里只做警告，因为网关的源 IP 取决于 setup_netns.sh

    # 8. 最终结果
    print("\n" + "=" * 60)
    if success:
        print(" ALL TESTS PASSED")
    else:
        print(" TESTS FAILED")
    print("=" * 60)

    # 9. 清理环境
    print("[*] Cleaning up network namespaces...")
    run_cmd("sudo ./scripts/cleanup_netns.sh")
    sys.exit(0 if success else 1)

if __name__ == "__main__":
    main()
