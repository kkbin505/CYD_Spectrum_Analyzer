#!/usr/bin/env python3
"""Receive raw 24-bit PCM from the CYD spectrum analyser over USB CDC.

Protocol ("ESDQ" frames, documented in README.md "USB 串口协议"):
  host -> device   'S' start stream, 'P' stop stream, 'I' print info line
  device -> host   24-byte little-endian header + packed signed 24-bit LE
                   samples + CRC32 (zlib) over header and samples

Only the standard library and pyserial are used:
  pip install pyserial

Examples:
  python pcm_receiver.py --port COM5 --info
  python pcm_receiver.py --port COM5 --out capture.wav --seconds 10
  python pcm_receiver.py --port COM5 --out capture.wav --fill-gaps
  python pcm_receiver.py --port COM5                      # stats only
"""

import argparse
import re
import struct
import sys
import time
import wave
import zlib
from collections import namedtuple

import serial

MAGIC = b'ESDQ'
# magic, seq, first_sample, status, n_samples, format
HEADER = struct.Struct('<4sIQIHH')
HEADER_SIZE = HEADER.size  # 24
CRC = struct.Struct('<I')
FORMAT_INT24 = 0
MAX_SAMPLES = 1024         # sanity limit; firmware sends 480
DEFAULT_FS = 48000
BAUD = 2000000             # ignored by native USB CDC, kept for clarity
IDLE_TIMEOUT_S = 3.0       # no bytes for this long -> reconnect
REPORT_INTERVAL_S = 5.0

STATUS_ADC_CLIP = 1 << 0
STATUS_I2S_OVF = 1 << 1
STATUS_TX_DROP = 1 << 2
STATUS_STREAM_START = 1 << 3

Frame = namedtuple('Frame', 'seq first_sample status n_samples payload')


class FrameReader:
    """Splits the byte stream into frames, resynchronising on the magic word."""

    def __init__(self, ser):
        self.ser = ser
        self.buf = bytearray()
        self.resyncs = 0
        self.crc_errors = 0

    def frames(self):
        """Yield Frame objects, or None when the port was idle for one read timeout."""
        while True:
            data = self.ser.read(self.ser.in_waiting or 1)
            if not data:
                yield None
                continue
            self.buf += data
            while True:
                frame = self._try_parse()
                if frame is None:
                    break
                yield frame

    def _try_parse(self):
        buf = self.buf
        while True:
            idx = buf.find(MAGIC)
            if idx < 0:
                # Keep the last 3 bytes: the magic may be split across reads.
                if len(buf) > 3:
                    self.resyncs += 1
                    del buf[:-3]
                return None
            if idx > 0:
                self.resyncs += 1
                del buf[:idx]
            if len(buf) < HEADER_SIZE:
                return None

            _, seq, first, status, n, fmt = HEADER.unpack_from(buf, 0)
            if fmt != FORMAT_INT24 or n == 0 or n > MAX_SAMPLES:
                # False magic hit or corrupted header: skip one byte and retry.
                del buf[:1]
                self.resyncs += 1
                continue

            body = HEADER_SIZE + n * 3
            total = body + CRC.size
            if len(buf) < total:
                return None
            (crc,) = CRC.unpack_from(buf, body)
            if zlib.crc32(memoryview(buf)[:body]) != crc:
                # Corrupt or truncated frame (e.g. a device-side TX timeout).
                # Skip one byte so a real frame starting inside it is found.
                self.crc_errors += 1
                del buf[:1]
                continue
            payload = bytes(buf[HEADER_SIZE:body])
            del buf[:total]
            return Frame(seq, first, status, n, payload)


class Session:
    """State that must survive a reconnect: the WAV file and running totals."""

    def __init__(self, out_path, fs, fill_gaps):
        self.out_path = out_path
        self.fs = fs
        self.fill_gaps = fill_gaps
        self.wav = None
        self.frames = 0
        self.bytes = 0
        self.dropped = 0          # frames missing according to seq
        self.lost_samples = 0     # samples missing according to first_sample
        self.clip = 0
        self.i2s_ovf = 0
        self.tx_drop = 0
        self.next_sample = None   # expected first_sample of the next frame

    def write(self, frame):
        if self.out_path and self.wav is None:
            self.wav = wave.open(self.out_path, 'wb')
            self.wav.setnchannels(1)
            self.wav.setsampwidth(3)  # signed 24-bit LE, same as the wire format
            self.wav.setframerate(self.fs)
        if self.wav is None:
            return
        if (self.fill_gaps and self.next_sample is not None
                and frame.first_sample > self.next_sample):
            gap = frame.first_sample - self.next_sample
            # Cap the padding so a device reset cannot write hours of silence.
            if gap <= self.fs * 10:
                self.wav.writeframes(bytes(gap * 3))
        self.wav.writeframes(frame.payload)

    def close(self):
        if self.wav is not None:
            self.wav.close()
            self.wav = None


def read_info(ser, wait_s=0.5):
    """Stop any running stream, print the device's info line, return its fields."""
    ser.reset_input_buffer()
    ser.write(b'PI')
    ser.flush()
    fields = {}
    end = time.time() + wait_s
    while time.time() < end:
        line = ser.readline()
        if not line:
            continue
        text = line.decode('ascii', errors='replace').strip()
        if text.startswith('#'):
            print(text)
        if text.startswith('# info'):
            fields = dict(re.findall(r'(\w+)=(\S+)', text))
            break
    return fields


def flag_names(status):
    names = []
    for bit, name in ((STATUS_ADC_CLIP, 'clip'), (STATUS_I2S_OVF, 'i2s_ovf'),
                      (STATUS_TX_DROP, 'tx_drop'), (STATUS_STREAM_START, 'start')):
        if status & bit:
            names.append(name)
    return names


def run_stream(port, session, deadline):
    """Stream until the deadline passes. Raises on serial failure or idle timeout."""
    with serial.Serial(port, BAUD, timeout=0.2) as ser:
        ser.reset_input_buffer()
        ser.write(b'S')
        ser.flush()
        print(f'streaming from {port}')

        reader = FrameReader(ser)
        expected_seq = None
        last_report = time.time()
        rep_bytes = rep_frames = rep_dropped = 0
        rep_flags = {'clip': 0, 'i2s_ovf': 0, 'tx_drop': 0}
        idle_since = None

        for frame in reader.frames():
            now = time.time()
            if frame is None:
                if idle_since is None:
                    idle_since = now
                elif now - idle_since > IDLE_TIMEOUT_S:
                    raise IOError('no data from device')
                if deadline and now >= deadline:
                    return
                continue
            idle_since = None

            restart = bool(frame.status & STATUS_STREAM_START)
            # A sequence gap means blocks were dropped on the device (no free
            # TX slot), cut by a TX timeout, or failed the CRC here. Frames
            # with STATUS_STREAM_START begin a new run and are not a gap.
            if expected_seq is not None and not restart:
                gap = (frame.seq - expected_seq) & 0xFFFFFFFF
                if gap:
                    rep_dropped += gap
                    session.dropped += gap
            expected_seq = (frame.seq + 1) & 0xFFFFFFFF

            if session.next_sample is not None and not restart:
                if frame.first_sample > session.next_sample:
                    session.lost_samples += frame.first_sample - session.next_sample
            if restart:
                session.next_sample = None  # never pad across a stop/start

            for name in flag_names(frame.status):
                if name in rep_flags:
                    rep_flags[name] += 1
            session.clip += bool(frame.status & STATUS_ADC_CLIP)
            session.i2s_ovf += bool(frame.status & STATUS_I2S_OVF)
            session.tx_drop += bool(frame.status & STATUS_TX_DROP)

            session.write(frame)
            session.next_sample = frame.first_sample + frame.n_samples
            session.frames += 1
            session.bytes += len(frame.payload)
            rep_frames += 1
            rep_bytes += len(frame.payload)

            if now - last_report >= REPORT_INTERVAL_S:
                span = now - last_report
                print(f'frames={rep_frames / span:5.1f}/s '
                      f'rate={rep_bytes / span / 1024:6.1f} KB/s '
                      f'dropped={rep_dropped} crc_err={reader.crc_errors} '
                      f'resyncs={reader.resyncs} clip={rep_flags["clip"]} '
                      f'i2s_ovf={rep_flags["i2s_ovf"]} tx_drop={rep_flags["tx_drop"]}')
                last_report = now
                rep_bytes = rep_frames = rep_dropped = 0
                rep_flags = dict.fromkeys(rep_flags, 0)

            if deadline and now >= deadline:
                return


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--port', required=True, help='e.g. COM5 (Windows) or /dev/ttyACM0')
    ap.add_argument('--out', help='write samples to this WAV file (24-bit)')
    ap.add_argument('--seconds', type=float, default=0,
                    help='stop after this many seconds (0 = until Ctrl+C)')
    ap.add_argument('--fs', type=int, default=None,
                    help=f'sample rate for the WAV header (default: from device, else {DEFAULT_FS})')
    ap.add_argument('--fill-gaps', action='store_true',
                    help='write zeros for dropped samples so the WAV time axis stays continuous')
    ap.add_argument('--info', action='store_true', help='print device info and exit')
    args = ap.parse_args()

    fs = args.fs
    try:
        with serial.Serial(args.port, BAUD, timeout=0.2) as ser:
            info = read_info(ser)
    except (serial.SerialException, OSError) as exc:
        if args.info:
            print(f'error: {exc}')
            return 1
        info = {}
    if args.info:
        return 0
    if fs is None:
        try:
            fs = int(info['fs'])
        except (KeyError, ValueError):
            fs = DEFAULT_FS
            print(f'# device info not available; assuming fs={fs}')

    deadline = time.time() + args.seconds if args.seconds > 0 else None
    session = Session(args.out, fs, args.fill_gaps)
    started = time.time()
    try:
        while True:
            try:
                run_stream(args.port, session, deadline)
            except (serial.SerialException, IOError, OSError) as exc:
                # Native USB re-enumerates the COM port on reset; keep retrying.
                print(f'# link lost ({exc}); retrying in 1 s')
                time.sleep(1.0)
            if deadline and time.time() >= deadline:
                break
    except KeyboardInterrupt:
        pass
    finally:
        # Best-effort: tell the device to stop streaming.
        try:
            with serial.Serial(args.port, BAUD, timeout=0.2) as ser:
                ser.write(b'P')
                ser.flush()
        except (serial.SerialException, OSError):
            pass
        session.close()

    elapsed = max(time.time() - started, 1e-6)
    print(f'done: frames={session.frames} dropped={session.dropped} '
          f'lost_samples={session.lost_samples} clip={session.clip} '
          f'i2s_ovf={session.i2s_ovf} tx_drop={session.tx_drop} '
          f'avg={session.bytes / elapsed / 1024:.1f} KB/s fs={fs} '
          f'out={args.out or "(none)"}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
