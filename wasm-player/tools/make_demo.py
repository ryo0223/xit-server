#!/usr/bin/env python3
"""Build the demo transport stream from the real capture.

The container only has a 16.00 s real capture (400 frames @25 fps) of the
1440x1080i service.  The brief asks for a 30-60 s demo, so the capture is
repeated twice with continuity counters, PTS/DTS and PCR rebased to form one
continuous 32.00 s transport stream.  No video is re-encoded; every byte of
video/audio ES is the original broadcast capture.
"""
import sys, os

SRC = sys.argv[1] if len(sys.argv) > 1 else '/tmp/hlsfix/hd-cap-real.ts'
DST = sys.argv[2] if len(sys.argv) > 2 else '/workspace/wasm-proto/demo.ts'
REPEAT = int(sys.argv[3]) if len(sys.argv) > 3 else 2
PKT = 188

def pkt_pts(b, o):
    return (((b[o] >> 1) & 7) << 30) | (b[o+1] << 22) | ((b[o+2] >> 1) << 15) | (b[o+3] << 7) | (b[o+4] >> 1)

def put_pts(b, o, pts):
    pts &= (1 << 33) - 1
    b[o] = (b[o] & 0xF0) | (((pts >> 30) & 7) << 1) | 1
    b[o+1] = (pts >> 22) & 0xFF
    b[o+2] = (((pts >> 15) & 0x7F) << 1) | 1
    b[o+3] = (pts >> 7) & 0xFF
    b[o+4] = ((pts & 0x7F) << 1) | 1

def main():
    d = bytearray(open(SRC, 'rb').read())
    assert d[0] == 0x47
    n = len(d) // PKT
    d = d[:n * PKT]
    # Learn the video PTS span to get an exact loop period.
    first_pts = last_pts = None
    for i in range(n):
        o = i * PKT
        pid = ((d[o+1] & 0x1f) << 8) | d[o+2]
        if pid != 256 or not (d[o+1] & 0x40):
            continue
        afc = (d[o+3] >> 4) & 3
        p = o + 4
        if afc & 2:
            p += 1 + d[p]
        if p + 14 <= o + PKT and d[p:p+3] == b'\x00\x00\x01' and (d[p+7] & 0x80):
            pts = pkt_pts(d, p + 9)
            if first_pts is None:
                first_pts = pts
            last_pts = pts
    period = last_pts - first_pts + 3600
    print(f'{n} packets, first video PTS {first_pts}, last {last_pts}, period {period/90000:.3f}s, repeat {REPEAT}')
    out = bytearray()
    lastcc = {}
    marked_audio = False
    for rep in range(REPEAT):
        off = rep * period
        for i in range(n):
            o = i * PKT
            pk = bytearray(d[o:o+PKT])
            pid = ((pk[1] & 0x1f) << 8) | pk[2]
            afc = (pk[3] >> 4) & 3
            has_payload = bool(afc & 1)
            if pid in lastcc:
                cc = lastcc[pid] if not has_payload else (lastcc[pid] + 1) & 15
            else:
                cc = pk[3] & 15
            pk[3] = (pk[3] & 0xF0) | cc
            lastcc[pid] = cc
            if rep > 0 and not marked_audio and pid == 257 and afc & 2 and pk[4] >= 1:
                # Mark the first audio packet of each repeated pass as a discontinuity,
                # so the demuxer drops the source capture's truncated trailing ADTS frame.
                pk[5] |= 0x80
                marked_audio = True
            p = 4
            if afc & 2:
                alen = pk[4]
                if alen >= 7 and (pk[5] & 0x10) and p + 7 <= PKT:
                    q = p + 1
                    base = (pk[q] << 25) | (pk[q+1] << 17) | (pk[q+2] << 9) | (pk[q+3] << 1) | (pk[q+4] >> 7)
                    ext = ((pk[q+4] & 1) << 8) | pk[q+5]
                    base = (base + off) & 0x1FFFFFFFF
                    pk[q] = (base >> 25) & 0xFF
                    pk[q+1] = (base >> 17) & 0xFF
                    pk[q+2] = (base >> 9) & 0xFF
                    pk[q+3] = (base >> 1) & 0xFF
                    pk[q+4] = ((base & 1) << 7) | 0x7E | ((ext >> 8) & 1)
                    pk[q+5] = ext & 0xFF
                p += 1 + alen
            if has_payload and (pk[1] & 0x40) and p + 14 <= o + PKT and pk[p:p+3] == b'\x00\x00\x01':
                flags = pk[p+7]
                if flags & 0x80:
                    put_pts(pk, p + 9, pkt_pts(pk, p + 9) + off)
                if flags & 0x40 and p + 19 <= o + PKT:
                    put_pts(pk, p + 14, pkt_pts(pk, p + 14) + off)
            out += pk
    open(DST, 'wb').write(out)
    print(f'wrote {DST}: {len(out)} bytes ({len(out)/188:.0f} packets, {len(out)*8/32e6:.2f} Mbit/s)')

if __name__ == '__main__':
    main()
