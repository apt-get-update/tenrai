#!/usr/bin/python3
"""What the phone's audio chip does, seen from the phone itself (tenrai-test.sh chip).

chip.py mixer              the chip's switches and PCMs that run, one "name = value" per line (read-only)
chip.py tone FREQ SECONDS  a sine, raw s16 stereo 48 kHz, on stdout
chip.py level FILE FREQ    how loud FREQ is in a raw s16 mono recording, and the noise beside it, in dB
"""
import array
import fcntl
import glob
import math
import struct
import sys

RATE = 48000
PEAK = 8231          # the tone: -12 dBFS


def ioctl(fd, nr, buf):
    """SNDRV_CTL_IOCTL_*: _IOWR('U', nr, buf)."""
    fcntl.ioctl(fd, 3 << 30 | len(buf) << 16 | ord("U") << 8 | nr, buf)


def controls(fd):
    """Every control of the card but the byte blobs: (name, values)."""
    head = bytearray(80)
    ioctl(fd, 0x10, head)
    count = struct.unpack_from("I", head, 12)[0]
    ids = array.array("B", bytes(64 * count))
    struct.pack_into("IIIIQ", head, 0, 0, count, 0, 0, ids.buffer_info()[0])
    ioctl(fd, 0x10, head)
    for i in range(struct.unpack_from("I", head, 8)[0]):
        ident = bytes(ids[64 * i:64 * i + 64])
        name = ident[16:60].split(b"\0")[0].decode()
        info = bytearray(272)
        info[:64] = ident
        value = bytearray(1224)
        value[:64] = ident
        try:
            ioctl(fd, 0x11, info)
            kind, access, n = struct.unpack_from("iII", info, 64)
            if kind not in (1, 2, 3) or not access & 1:
                continue
            ioctl(fd, 0x12, value)
        except OSError:
            continue
        if kind == 3:
            item = struct.unpack_from("I", value, 72)[0]
            struct.pack_into("I", info, 84, item)
            ioctl(fd, 0x11, info)
            yield name, info[88:152].split(b"\0")[0].decode()
        else:
            yield name, " ".join(str(v) for v in struct.unpack_from("%dq" % min(n, 8), value, 72))


def mixer():
    with open("/dev/snd/controlC0", "rb", buffering=0) as f:
        for name, value in controls(f):
            print(name, "=", value)
    for path in sorted(glob.glob("/proc/asound/card0/pcm*/sub0/status")):
        with open(path, encoding="utf-8") as f:
            if "RUNNING" in f.read(40):
                with open(path.replace("status", "info"), encoding="utf-8") as i:
                    pcm = next(x.split(": ")[1].strip() for x in i if x.startswith("id:"))
                print("PCM", pcm, "= running")


def tone(freq, seconds):
    # A second holds a whole number of cycles, so it repeats with no click.
    block = array.array("h", [s for i in range(RATE) for s in
                              [round(PEAK * math.sin(2 * math.pi * freq * i / RATE))] * 2]).tobytes()
    for _ in range(seconds):
        sys.stdout.buffer.write(block)


def power(data, freq):
    """Goertzel over windows of 0.1 s (Hann): the mean power at freq."""
    n = RATE // 10
    hann = [0.5 - 0.5 * math.cos(2 * math.pi * i / n) for i in range(n)]
    coef = 2 * math.cos(2 * math.pi * freq / RATE)
    total = windows = 0
    for start in range(0, len(data) - n + 1, n):
        a = b = 0.0
        for i in range(n):
            a, b = data[start + i] * hann[i] + coef * a - b, a
        total += (a * a + b * b - coef * a * b) / (n / 4 * 32768) ** 2
        windows += 1
    return 10 * math.log10(max(total / max(windows, 1), 1e-15))


def level(path, freq):
    data = array.array("h")
    with open(path, "rb") as f:
        raw = f.read()
    data.frombytes(raw[:len(raw) // 2 * 2])
    data = data[RATE // 2:RATE * 2]       # past the start, 1.5 s
    noise = max(power(data, freq + d) for d in (-300, -200, 200, 300))
    print("tone %.1f noise %.1f" % (power(data, freq), noise))


if __name__ == "__main__":
    if sys.argv[1] == "mixer":
        mixer()
    elif sys.argv[1] == "tone":
        tone(int(sys.argv[2]), int(sys.argv[3]))
    else:
        level(sys.argv[2], int(sys.argv[3]))
