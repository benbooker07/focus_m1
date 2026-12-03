#!/usr/bin/env python3
"""Stream test frames to the handheld over Wi-Fi (Tabella M2 prototype).

Join the handheld's network first (tabella-dev), then from ~/esp/focus_m1:
    python3 tools/send_frames.py
Frames are the pre-split slices in main/frames (*_s<split>_top/bot.jpg).
A fake camera cycles through them at --src-fps; the handheld pulls frames by
sending READY, and each READY gets the newest frame (latest wins, on the host).
"""
import argparse
import glob
import os
import select
import socket
import struct
import sys
import time

HDR = struct.Struct('<2sBBHBBHHHI')   # must match pkt_hdr_t in main.c (18 bytes)
READY = struct.Struct('<2sBBH')       # must match ready_t in main.c (6 bytes)
TYPE_SLICE, TYPE_READY = 1, 2
CHUNK = 1382                          # payload per packet: 18 + 1382 = 1400 bytes


def load(folder, split):
    frames = []
    for top in sorted(glob.glob(os.path.join(folder, f'*_s{split}_top.jpg'))):
        bot = top.replace('_top.jpg', '_bot.jpg')
        with open(top, 'rb') as a, open(bot, 'rb') as b:
            frames.append((a.read(), b.read()))
    return frames


def is_ready(data):
    if len(data) != READY.size:
        return False
    magic, version, kind, _ = READY.unpack(data)
    return magic == b'TB' and version == 1 and kind == TYPE_READY


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--host', default='192.168.4.1')
    ap.add_argument('--port', type=int, default=5000)
    ap.add_argument('--src-fps', type=float, default=30, help='fake camera frame rate')
    ap.add_argument('--timeout', type=float, default=0.3, help='resend if no READY in this many seconds')
    ap.add_argument('--split', type=int, default=328, help='rows in the top slice')
    ap.add_argument('--dir', default='main/frames')
    args = ap.parse_args()

    frames = load(args.dir, args.split)
    if not frames:
        sys.exit(f'no *_s{args.split}_top.jpg frames in {args.dir}')
    print(f'{len(frames)} frames, sending to {args.host}:{args.port} on request (Ctrl+C to stop)')

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1 << 20)
    dest = (args.host, args.port)
    rows = (0, args.split)
    t0 = time.monotonic()
    fid, credits = 0, 1                 # one frame allowed before the first READY
    sent, sent_bytes, timeouts = 0, 0, 0
    t_report = t0

    while True:
        # Wait for permission: READY from the handheld, or a timeout (lost READY)
        if credits == 0:
            r, _, _ = select.select([sock], [], [], args.timeout)
            if not r:
                timeouts += 1
                credits = 1
        while select.select([sock], [], [], 0)[0]:
            data, _ = sock.recvfrom(64)
            if is_ready(data):
                credits = min(credits + 1, 2)

        if credits > 0:
            # Newest frame from the fake camera
            slices = frames[int((time.monotonic() - t0) * args.src_fps) % len(frames)]
            for i, data in enumerate(slices):
                n = (len(data) + CHUNK - 1) // CHUNK
                for c in range(n):
                    hdr = HDR.pack(b'TB', 1, TYPE_SLICE, fid & 0xFFFF, i, len(slices), rows[i], c, n, len(data))
                    sock.sendto(hdr + data[c * CHUNK:(c + 1) * CHUNK], dest)
                sent_bytes += len(data)
            fid += 1
            sent += 1
            credits -= 1

        now = time.monotonic()
        if now - t_report >= 2:
            dt = now - t_report
            print(f'sent {sent / dt:5.1f} fps, {sent_bytes * 8 / dt / 1e6:4.1f} Mbit/s, {timeouts} timeouts')
            t_report, sent, sent_bytes, timeouts = now, 0, 0, 0


if __name__ == '__main__':
    try:
        main()
    except KeyboardInterrupt:
        pass
