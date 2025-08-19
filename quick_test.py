#!/usr/bin/env python3
"""
Quick UDP test client with fixed server IP/port.
Sends "GET" and waits for base64-encoded JPEG chunks with header !IHH.
Writes decoded JPEG to frame_quick.jpg in the current folder.
"""
import socket
import struct
import time
import base64
from datetime import datetime
import argparse
import signal
import sys

SERVER_IP = '192.168.1.4'
SERVER_PORT = 1234
LOCAL_PORT = 5050
TIMEOUT = 10.0

HEADER_FMT = '!IHH'
HEADER_SIZE = struct.calcsize(HEADER_FMT)


def main():
    parser = argparse.ArgumentParser(description='Quick UDP test client')
    parser.add_argument('--stream', action='store_true', help='Use START/STOP streaming mode instead of single GET')
    args = parser.parse_args()

    mode = 'START/STOP stream' if args.stream else 'GET'
    print(f"Quick test: mode={mode}, server={SERVER_IP}:{SERVER_PORT} (local port {LOCAL_PORT})")

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.bind(("", LOCAL_PORT))
    except OSError as e:
        print(f"Warning: failed to bind local port {LOCAL_PORT}: {e}; falling back to ephemeral port")
        sock.bind(("", 0))
    local = sock.getsockname()
    print(f"Local socket bound to {local}")
    sock.settimeout(1.0)

    try:
        if args.stream:
            sock.sendto(b"START", (SERVER_IP, SERVER_PORT))
        else:
            sock.sendto(b"GET", (SERVER_IP, SERVER_PORT))
    except Exception as e:
        print("Failed to send GET:", e)
        sock.close()
        return

    start = time.time()
    frames = {}
    addr = None
    running = True

    def handle_int(sig, frame):
        nonlocal running
        print("Interrupted, stopping")
        running = False

    signal.signal(signal.SIGINT, handle_int)
    try:
        while True:
                if not running:
                    break
                if not args.stream and time.time() - start > TIMEOUT:
                    print("Timed out waiting for frame packets")
                    return
            try:
                data, addr = sock.recvfrom(4096)
            except socket.timeout:
                continue
            if not data:
                continue
            if len(data) < HEADER_SIZE:
                print("Received short packet (no header), ignoring")
                continue
            header = data[:HEADER_SIZE]
            payload = data[HEADER_SIZE:]
            try:
                frame_id, total_chunks, chunk_idx = struct.unpack(HEADER_FMT, header)
            except Exception:
                print("Invalid header, ignoring")
                continue

            if frame_id not in frames:
                frames[frame_id] = {'total': total_chunks, 'chunks': {}, 'last': time.time()}
                print(f"Receiving frame {frame_id} with {total_chunks} chunks from {addr}")
            frames[frame_id]['chunks'][chunk_idx] = payload
            frames[frame_id]['last'] = time.time()
            got = len(frames[frame_id]['chunks'])
            print(f"frame {frame_id}: got {got}/{total_chunks} (chunk {chunk_idx})")
                if got == total_chunks:
                # assemble base64
                out = bytearray()
                for i in range(total_chunks):
                    ch = frames[frame_id]['chunks'].get(i)
                    if ch is None:
                        print("missing chunk", i)
                        break
                    out.extend(ch)
                b64data = bytes(out)
                try:
                    jpg = base64.b64decode(b64data)
                except Exception as e:
                    print("base64 decode failed:", e)
                    # write raw for debugging
                    fname = f"frame_quick_raw_{frame_id}.b64"
                    with open(fname, 'wb') as f:
                        f.write(b64data)
                    print(f"Wrote raw base64 payload to {fname}")
                else:
                    fname = f"frame_quick_{frame_id}.jpg"
                    with open(fname, 'wb') as f:
                        f.write(jpg)
                    print(f"Saved decoded JPEG to {fname} ({len(jpg)} bytes)")
                # if in GET mode, finish after first frame
                if not args.stream:
                    break
                else:
                    # in stream mode, keep frames but clean old
                    # write frame to file and continue
                    print(f"stream: saved frame {frame_id}")
                    # remove old frames to avoid memory growth
                    frames.clear()
    finally:
        try:
            if args.stream:
                sock.sendto(b"STOP", (SERVER_IP, SERVER_PORT))
        except Exception:
            pass
        sock.close()


if __name__ == '__main__':
    main()
