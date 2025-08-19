#!/usr/bin/env python3
"""
Simple UDP streaming receiver for the ESP32 server.
Usage: udp_client_receiver.py --server 192.168.1.4 --port 1234
Sends START, receives chunked frames with header !IHH, displays frames in a window (no saving).
Ctrl-C to stop, sends STOP before exit.
"""
import socket
import struct
import argparse
import base64
import signal
import sys
import time

# OpenCV/numpy are required to display the stream
try:
    import cv2
    import numpy as np
except Exception as e:
    print("This script requires opencv-python and numpy. Install with: pip install opencv-python numpy")
    raise

HEADER_FMT = '!IHH'
HEADER_SIZE = struct.calcsize(HEADER_FMT)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--server', required=True)
    parser.add_argument('--port', type=int, default=1234)
    parser.add_argument('--local', type=int, default=0)
    args = parser.parse_args()

    addr = (args.server, args.port)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.bind(("", args.local))
    except OSError as e:
        print("Warning: failed to bind local port, using ephemeral", e)
        sock.bind(("", 0))
    sock.settimeout(1.0)

    running = True

    def onint(sig, frame):
        nonlocal running
        running = False

    signal.signal(signal.SIGINT, onint)

    print(f"Sending START to {addr}")
    sock.sendto(b"START", addr)

    frames = {}

    # FPS tracking
    last_fps_time = time.time()
    frame_count = 0
    fps = 0.0

    try:
        cv2.namedWindow('stream', cv2.WINDOW_AUTOSIZE)
        while running:
            try:
                data, source = sock.recvfrom(8192)
            except socket.timeout:
                # allow cv2 window events to process
                if cv2.waitKey(1) & 0xFF == ord('q'):
                    running = False
                continue
            if len(data) < HEADER_SIZE:
                continue
            h = data[:HEADER_SIZE]
            payload = data[HEADER_SIZE:]
            try:
                fid, total, idx = struct.unpack(HEADER_FMT, h)
            except Exception:
                continue
            # initialize frame entry with preallocated list and remaining counter
            if fid not in frames:
                # guard against zero/invalid total
                if total == 0:
                    continue
                try:
                    frames[fid] = {'total': total, 'chunks': [None] * total, 'remaining': total}
                except Exception:
                    # allocation failed or total too large
                    print(f"Failed to allocate chunk list for frame {fid} total={total}")
                    continue
                print(f"New frame {fid} total={total}")

            entry = frames[fid]
            # only accept this chunk if not already present
            if idx < entry['total'] and entry['chunks'][idx] is None:
                entry['chunks'][idx] = payload
                entry['remaining'] -= 1

            # if all chunks received, assemble and decode
            if entry['remaining'] == 0:
                try:
                    jpg_bytes = b''.join(entry['chunks'])
                except Exception as e:
                    print(f"Failed to join chunks for frame {fid}: {e}")
                    del frames[fid]
                    continue

                # fast check: if data looks like JPEG (starts with 0xFFD8), skip base64
                if jpg_bytes.startswith(b"\xFF\xD8"):
                    final_jpg = jpg_bytes
                else:
                    # try base64 decode as fallback (server may send base64 in some configs)
                    try:
                        final_jpg = base64.b64decode(jpg_bytes)
                    except Exception:
                        final_jpg = jpg_bytes

                # decode JPEG to image and display
                arr = np.frombuffer(final_jpg, dtype=np.uint8)
                img = cv2.imdecode(arr, cv2.IMREAD_COLOR)
                if img is None:
                    print(f"Failed to decode frame {fid}")
                else:
                    # update FPS
                    frame_count += 1
                    now = time.time()
                    elapsed = now - last_fps_time
                    if elapsed >= 1.0:
                        fps = frame_count / elapsed
                        frame_count = 0
                        last_fps_time = now
                    # draw FPS on image
                    text = f"FPS: {fps:.1f}"
                    cv2.putText(img, text, (10, 30), cv2.FONT_HERSHEY_SIMPLEX,
                                0.8, (0, 255, 0), 2, cv2.LINE_AA)
                    cv2.imshow('stream', img)
                    # quick check for 'q' to quit
                    if cv2.waitKey(1) & 0xFF == ord('q'):
                        running = False

                # cleanup frame entry
                del frames[fid]
    finally:
        try:
            print("Sending STOP")
            sock.sendto(b"STOP", addr)
        except Exception:
            pass
        sock.close()
        try:
            cv2.destroyAllWindows()
        except Exception:
            pass


if __name__ == '__main__':
    main()
