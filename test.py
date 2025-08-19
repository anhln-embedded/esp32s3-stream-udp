#!/usr/bin/env python3
"""
Simple UDP tester for device UDP server (default port 1234).
Sends a message (or file contents), waits for reply, prints reply and RTT.
This version reuses a single socket so source port stays consistent, handles Ctrl+C
cleanly and supports a verbose mode.
"""
import argparse
import socket
import time
import sys
from pathlib import Path


def main():
    p = argparse.ArgumentParser(description="UDP test client (send -> wait for ACK)")
    # Positional host kept for backward compatibility but made optional so
    # --server-ip can be used instead.
    p.add_argument("host", nargs='?', help="Target IP or hostname (device). Can also use --server-ip")
    p.add_argument("-p", "--port", dest="port", type=int, default=1234, help="Target UDP port (default 1234). Can also use --server-port")
    p.add_argument("--server-ip", dest="server_ip", help="Alternative to positional host")
    p.add_argument("--server-port", dest="server_port", type=int, help="Alternative to -p/--port")
    p.add_argument("-m", "--message", default="hello from pc", help="Message text to send")
    p.add_argument("-f", "--file", type=Path, help="Send file contents (binary) instead of text")
    p.add_argument("-c", "--count", type=int, default=1, help="Number of packets to send")
    p.add_argument("-t", "--timeout", type=float, default=2.0, help="Recv timeout in seconds")
    p.add_argument("-v", "--verbose", action="store_true", help="Verbose output")
    args = p.parse_args()

    if args.file:
        if not args.file.exists():
            print("File not found:", args.file, file=sys.stderr)
            sys.exit(2)
        data = args.file.read_bytes()
    else:
        data = args.message.encode("utf-8")

    # Resolve target host/port: explicit flags override positional/flag values.
    target_host = args.server_ip if args.server_ip else args.host
    target_port = args.server_port if args.server_port else args.port
    if not target_host:
        p.error("target host required (positional 'host' or --server-ip)")

    print(f"Sending to {target_host}:{target_port} (count={args.count}, timeout={args.timeout}s)")

    success = 0

    # Create and reuse a single socket so the source port remains stable.
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.settimeout(args.timeout)
        # Optional: bind to 0.0.0.0:0 to make the local endpoint visible
        sock.bind(("0.0.0.0", 0))
        local_addr = sock.getsockname()
        if args.verbose:
            print(f"Local socket bound to {local_addr[0]}:{local_addr[1]}")

        for i in range(1, args.count + 1):
            try:
                if args.verbose:
                    print(f"[{i}] -> sending {len(data)} bytes to {target_host}:{target_port}")
                t0 = time.time()
                sock.sendto(data, (target_host, target_port))

                try:
                    resp, addr = sock.recvfrom(65536)
                    rtt_ms = (time.time() - t0) * 1000.0
                    resp_preview = resp.decode(errors="replace")
                    print(f"[{i}] Reply from {addr[0]}:{addr[1]} {len(resp)} bytes, RTT={rtt_ms:.1f} ms -> {resp_preview!r}")
                    success += 1
                except socket.timeout:
                    print(f"[{i}] TIMEOUT (no response)")

            except KeyboardInterrupt:
                print("\nInterrupted by user")
                break

            # small pause so device/logs are readable
            time.sleep(0.1)

    finally:
        try:
            sock.close()
        except Exception:
            pass

    print(f"Done: {success}/{args.count} replies received")


if __name__ == "__main__":
    main()