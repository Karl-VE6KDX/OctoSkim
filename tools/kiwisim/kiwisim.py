#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Web-888 / KiwiSDR receiver simulator for testing OctoSkim's Web-888 source (0.39.0).

Speaks the receiver's websocket "SND" protocol in IQ mode, the way the Web-888 firmware (RaspSDR/server, a KiwiSDR
fork) does: SET auth / AR OK / mod=iq / keepalive in, MSG lines and SND frames (int16 big-endian IQ) out.

Each channel carries, timed by the PC clock as a real receiver's would be:
  - a WSPR signal 1500 Hz above the band's WSPR dial (K1ABC FN42 37, every even minute),
  - FT8, played from tests/data/ft8/*.wav every 15 s, on the band's FT8 dial,
  - a CW station (25 WPM "CQ TEST W1AW W1AW") 30 % of the channel width below the centre.

  python3 tools/kiwisim/kiwisim.py [--port 8073] [--rate 12000|24000|36000] [--password pw] [--channels 12] [--others 0]
"""
import argparse, base64, urllib.parse, glob, hashlib, os, socket, struct, threading, time, wave
import numpy as np

ap = argparse.ArgumentParser()
ap.add_argument("--port", type=int, default=8073)
ap.add_argument("--rate", type=int, default=12000, choices=[12000, 24000, 36000])
ap.add_argument("--password", default="")
ap.add_argument("--channels", type=int, default=12)
ap.add_argument("--others", type=int, default=0, help="channels other programs use (shown on /status and taken from the free ones)")
ap.add_argument("--gps-good", type=int, default=7)
ap.add_argument("--fixes-min", type=int, default=40)
ap.add_argument("--drop-after", type=float, default=0, help="close each connection after this many seconds (reconnect test)")
ap.add_argument("--wspr-db", type=float, default=-12, help="WSPR SNR in 2500 Hz")
ap.add_argument("--ft8-dir", default="", help="play these 15 s FT8 recordings (12 kHz WAV) instead of tests/data/ft8")
ap.add_argument("--wspr-dir", default="", help="play these 2-minute WSPR slot recordings (12 kHz WAV, 1400-1600 Hz) instead of one made-up station (12 kHz IQ only)")
ap.add_argument("--fst4-dir", default="", help="play these 60 s FST4-60 recordings (12 kHz WAV, audio from the WSPR dial) on 630 and 2200 m (12 kHz IQ only)")
ap.add_argument("--true-rate", type=float, default=0, help="send the IQ at this real rate while still announcing --rate (a 36 kHz Web-888 sends 36923 a second)")
ap.add_argument("--band-tag", action="store_true", help="the made-up WSPR station sends a power that names its band (2200 m 0 dBm, 630 m 3, 160 m 7, ... 6 m 40), to check that each band's spots carry the right band")
ap.add_argument("--demo", action="store_true", help="several CW stations instead of one (for screenshots)")
args = ap.parse_args()
RATE = args.rate
TRUE = args.true_rate or RATE

WSPR = {"2200": .1360, "630": .4742, "160": 1.8366, "80": 3.5686, "60": 5.3647, "40": 7.0386, "30": 10.1387, "20": 14.0956,
        "17": 18.1046, "15": 21.0946, "12": 24.9246, "10": 28.1246, "6": 50.293}
FT8 = [1.840, 3.573, 5.357, 7.074, 10.136, 14.074, 18.100, 21.074, 24.915, 28.074, 50.313]

# ---- WSPR encoder (the standard one: pack, K=32 r=1/2 convolutional code, bit-reversal interleave, sync) ----
SYNC = [1,1,0,0,0,0,0,0,1,0,0,0,1,1,1,0,0,0,1,0,0,1,0,1,1,1,1,0,0,0,0,0,0,0,1,0,0,1,0,1,0,0,0,0,0,0,1,0,1,1,0,0,1,1,0,1,0,0,0,1,
        1,0,1,0,0,0,0,1,1,0,1,0,1,0,1,0,1,0,0,1,0,0,1,0,1,1,0,0,0,1,1,0,1,0,1,0,0,0,1,0,0,0,0,0,1,0,0,1,0,0,1,1,1,0,1,1,0,0,
        1,1,0,1,0,0,0,1,1,1,0,0,0,0,0,1,0,1,0,0,1,1,0,0,0,0,0,0,0,1,1,0,1,0,1,1,0,0,0,1,1,0,0,0]

def wspr_symbols(call, grid, dbm):
    def cv(ch):
        return 36 if ch == " " else int(ch) if ch.isdigit() else ord(ch) - 55
    c = call.upper()
    if not c[2].isdigit(): c = " " + c
    c = (c + "      ")[:6]
    n = cv(c[0]); n = n * 36 + cv(c[1]); n = n * 10 + cv(c[2])
    for k in range(3, 6): n = n * 27 + cv(c[k]) - 10
    g = grid.upper()
    m1 = (179 - 10 * (ord(g[0]) - 65) - int(g[2])) * 180 + 10 * (ord(g[1]) - 65) + int(g[3])
    m = m1 * 128 + dbm + 64
    b = [(n >> 20) & 255, (n >> 12) & 255, (n >> 4) & 255, ((n & 15) << 4) | ((m >> 18) & 15), (m >> 10) & 255, (m >> 2) & 255, (m & 3) << 6, 0, 0, 0, 0]
    bits = []
    for byte in b:
        for i in range(7, -1, -1): bits.append((byte >> i) & 1)
    bits = bits[:81]
    reg, conv = 0, []
    for bit in bits:
        reg = ((reg << 1) | bit) & 0xFFFFFFFF
        conv.append(bin(reg & 0xF2D05351).count("1") & 1)
        conv.append(bin(reg & 0xE4613C47).count("1") & 1)
    out, i = [0] * 162, 0
    for j in range(256):
        p = int("{:08b}".format(j)[::-1], 2)
        if p < 162: out[p] = conv[i]; i += 1
    return [SYNC[k] + 2 * out[k] for k in range(162)]

WSYM = np.array(wspr_symbols("K1ABC", "FN42", 37))
DBM = [0, 3, 7, 10, 13, 17, 20, 23, 27, 30, 33, 37, 40, 43, 47, 50]
WSYMB = {b: np.array(wspr_symbols("K1ABC", "FN42", DBM[i])) for i, b in enumerate(WSPR)}

# ---- FT8: the test recordings, made analytic (12 kHz) ----
FT8WAV = []
here = os.path.dirname(os.path.abspath(__file__))
for p in sorted(glob.glob(os.path.join(args.ft8_dir, "*.wav") if args.ft8_dir else os.path.join(here, "..", "..", "tests", "data", "ft8", "*.wav"))):
    with wave.open(p) as w:
        a = np.frombuffer(w.readframes(w.getnframes()), dtype="<i2").astype(np.float64) / 32768.0
    n = 15 * 12000
    a = np.pad(a[:n], (0, max(0, n - len(a))))
    s = np.fft.fft(a); s[n // 2 + 1:] = 0; s[1:n // 2] *= 2
    FT8WAV.append(np.fft.ifft(s))

# Real WSPR slots (--wspr-dir), analytic at 12 kHz: audio 1500 Hz = the WSPR band centre
WSPRWAV = []
for p in sorted(glob.glob(os.path.join(args.wspr_dir, "*.wav"))) if args.wspr_dir else []:
    with wave.open(p) as w:
        a = np.frombuffer(w.readframes(w.getnframes()), dtype="<i2").astype(np.float64) / 32768.0
    n = 120 * 12000
    a = np.pad(a[:n], (0, max(0, n - len(a))))  # a WSJT-X slot recording starts at the even minute
    s = np.fft.fft(a); s[n // 2 + 1:] = 0; s[1:n // 2] *= 2
    WSPRWAV.append(np.fft.ifft(s))

# FST4-60 periods (--fst4-dir), analytic at 12 kHz: audio 0 Hz = the WSPR dial (as WSJT-X records them)
FST4WAV = []
for p in sorted(glob.glob(os.path.join(args.fst4_dir, "*.wav"))) if args.fst4_dir else []:
    with wave.open(p) as w:
        a = np.frombuffer(w.readframes(w.getnframes()), dtype="<i2").astype(np.float64) / 32768.0
    n = 60 * 12000
    a = np.pad(a[:n], (0, max(0, n - len(a))))
    s = np.fft.fft(a); s[n // 2 + 1:] = 0; s[1:n // 2] *= 2
    FST4WAV.append(np.fft.ifft(s))

# --demo: several CW stations at different speeds (call, offset as a fraction of the rate, WPM, level)
CWDEMO = [("CQ TEST K3LR K3LR TEST", -0.30, 28, 20), ("CQ CQ DE VE7CC VE7CC K", -0.27, 22, 8), ("TEST N6RO N6RO", -0.24, 32, 12),
          ("CQ JA3YBK JA3YBK", -0.33, 25, 4), ("CQ SKCC K5ZD K5ZD", -0.21, 18, 6)]

def ft8_iq(rate, shift_hz):
    """15 s of FT8 at `rate`, `shift_hz` from the centre (the dial is at shift_hz)."""
    out = []
    for z in FT8WAV:
        n = len(z); up = rate // 12000
        if up > 1:
            s = np.fft.fft(z); S = np.zeros(n * up, complex); S[:n // 2] = s[:n // 2]; S[-n // 2:] = s[-n // 2:]
            z = np.fft.ifft(S) * up
        t = np.arange(len(z)) / rate
        out.append(z * np.exp(2j * np.pi * shift_hz * t) * 0.5)
    return out

MORSE = {"A": ".-", "B": "-...", "C": "-.-.", "D": "-..", "E": ".", "F": "..-.", "G": "--.", "H": "....", "I": "..", "J": ".---",
         "K": "-.-", "L": ".-..", "M": "--", "N": "-.", "O": "---", "P": ".--.", "Q": "--.-", "R": ".-.", "S": "...", "T": "-",
         "U": "..-", "V": "...-", "W": ".--", "X": "-..-", "Y": "-.--", "Z": "--..", "1": ".----", "2": "..---", "3": "...--",
         "4": "....-", "5": ".....", "6": "-....", "7": "--...", "8": "---..", "9": "----.", "0": "-----"}
def keying(msg):
    k = []
    for wd in msg.split():
        for ch in wd:
            for e in MORSE[ch]: k += [1] * (1 if e == "." else 3) + [0]
            k += [0, 0]
        k += [0] * 4
    return np.array(k + [0] * 14)
CWKEY = keying("CQ TEST W1AW W1AW CQ TEST W1AW W1AW")
DOT = 1.2 / 25
CWS = [(keying(m + " " + m), o, 1.2 / w, a) for m, o, w, a in CWDEMO] if args.demo else [(CWKEY, -0.30, DOT, 20)]

busy = [0]
lock = threading.Lock()

def frame(op, payload):
    n = len(payload)
    h = bytes([0x80 | op]) + (bytes([n]) if n < 126 else bytes([126]) + struct.pack(">H", n) if n < 65536 else bytes([127]) + struct.pack(">Q", n))
    return h + payload

def read_frame(f):
    h = f.read(2)
    if len(h) < 2: return None, None
    n = h[1] & 127
    if n == 126: n = struct.unpack(">H", f.read(2))[0]
    elif n == 127: n = struct.unpack(">Q", f.read(8))[0]
    mask = f.read(4) if h[1] & 128 else b"\0\0\0\0"
    d = bytearray(f.read(n))
    for i in range(n): d[i] ^= mask[i & 3]
    return h[0] & 15, bytes(d)

def client(c, addr, num):
    f = c.makefile("rb")
    req = b""
    while not req.endswith(b"\r\n\r\n"):
        ch = f.read(1)
        if not ch: return
        req += ch
    lines = req.decode(errors="replace").split("\r\n")
    path = lines[0].split()[1] if len(lines[0].split()) > 1 else ""
    key = next((l.split(":", 1)[1].strip() for l in lines if l.lower().startswith("sec-websocket-key")), "")
    if path == "/status":  # the receiver's status page, as a private Web-888 answers it (users_max = its channels)
        with lock:
            body = ("status=private\noffline=no\nname=kiwisim\nusers=%d\nusers_max=%d\npreempt=0\ngps_good=%d\nfixes=1234\n"
                    "fixes_min=%d\nasl=560\ngps=(54.890623, -112.299136)\nsw_version=Web888_v2026.1106\n" % (busy[0] + args.others, args.channels, args.gps_good, args.fixes_min))
        c.sendall(("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n\r\n%s" % (len(body), body)).encode()); c.close(); return
    if not path.endswith("/SND") or not key:
        c.sendall(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n"); c.close(); return
    acc = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
    c.sendall(("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n" % acc).encode())
    send = lambda s: c.sendall(frame(2, ("MSG " + s).encode()))  # a Web-888 sends its MSG lines as binary frames
    with lock:
        if busy[0] + args.others >= args.channels:
            send("too_busy=%d" % args.channels); time.sleep(0.5); c.close(); return
        busy[0] += 1
    state = {"freq": None, "le": False, "quit": False, "authed": False}
    print("[%d] %s connected (%s)" % (num, addr[0], path), flush=True)
    def reader():
        while not state["quit"]:
            try: op, d = read_frame(f)
            except Exception: op = None
            if op is None or op == 8: state["quit"] = True; break
            if op != 1: continue
            m = d.decode(errors="replace")
            if m.startswith("SET auth"):
                pw = (m.split("p=", 1)[1].split() or [""])[0] if "p=" in m else ""
                pw = "" if pw == "#" else urllib.parse.unquote(pw)
                if args.password and pw != args.password:
                    send("badp=1"); state["quit"] = True; break
                send("badp=0"); send("audio_init=0 audio_rate=%d sample_rate=%.3f" % (RATE, RATE * 1.0000946)); state["authed"] = True
            elif m.startswith("SET mod=iq"):
                kv = dict(p.split("=", 1) for p in m.split()[1:] if "=" in p)
                state["freq"] = float(kv["freq"]) / 1000.0
                print("[%d] tuned %.3f kHz (cuts %s..%s)" % (num, float(kv["freq"]), kv.get("low_cut"), kv.get("high_cut")), flush=True)
            elif m.startswith("SET STATS_UPD"):  # the receiver's GPS figures, as a Web-888 with a fix answers
                send('stats_cb={"ac":0,"wc":0,"ga":0,"gt":%d,"gg":%d,"gf":%d,"gc":122.880000,"go":%d,"gr":"DO34uv","ad":0}'
                     % (args.gps_good, args.gps_good, 1234, 3 if args.gps_good else 0))
            elif m.startswith("SET little-endian"): state["le"] = True
    threading.Thread(target=reader, daemon=True).start()
    seq, n0, FR = 0, 0, 512
    t_conn = time.time()
    rng = np.random.default_rng(num)
    ft8 = None; ph_w = 0.0; ph_cw = [0.0] * len(CWS)
    try:
        while not state["quit"]:
            if state["freq"] is None: time.sleep(0.05); continue
            if ft8 is None:
                centre = state["freq"]
                t0 = time.time(); n0 = 0
                band = min(WSPR, key=lambda b: abs(WSPR[b] - centre))
                w_off = (WSPR[band] - centre) * 1e6 + 1500.0
                f8 = min(FT8, key=lambda d: abs(d - centre)); f8_off = (f8 - centre) * 1e6
                ft8 = ft8_iq(RATE, f8_off) if f8_off > -RATE * 0.47 and f8_off + 3000 < RATE * 0.47 else []
                cw_off = -0.30 * RATE
                noise = 10 ** (-60 / 20)  # about -60 dBFS
                w_amp = noise * np.sqrt(2 * 2500 / RATE * 10 ** (args.wspr_db / 10)) if abs(w_off) < RATE * 0.47 else 0
                print("[%d] band %sm: WSPR at %+.0f Hz%s, FT8 %s, CW at %+.0f Hz" % (num, band, w_off, "" if w_amp else " (outside)", "%+.0f Hz" % f8_off if ft8 else "outside", cw_off), flush=True)
            due = t0 + (n0 + FR) / TRUE
            d = due - time.time()
            if d > 0: time.sleep(d)
            t = t0 + (n0 + np.arange(FR)) / TRUE
            x = (rng.normal(0, noise, FR) + 1j * rng.normal(0, noise, FR))
            if w_amp and WSPRWAV and RATE == 12000:
                k = (int(t[0] // 120) + num) % len(WSPRWAV); i0 = (np.mod(t, 120.0) * 12000).astype(int) % (120 * 12000)
                x = x + WSPRWAV[k][i0] * np.exp(2j * np.pi * (w_off - 1500.0) * t) * noise * 25
            elif w_amp:
                ts = np.mod(t, 120.0) - 1.0
                on = (ts >= 0) & (ts < 162 * 8192 / 12000)
                sym = np.clip((ts * 12000 / 8192).astype(int), 0, 161)
                fr = w_off + ((WSYMB[band] if args.band_tag else WSYM)[sym] - 1.5) * 12000 / 8192
                ph = ph_w + np.cumsum(2 * np.pi * fr / TRUE); ph_w = ph[-1] % (2 * np.pi)
                x = x + on * w_amp * np.exp(1j * ph)
            if FST4WAV and RATE == 12000 and band in ("630", "2200") and abs(w_off) < RATE * 0.47:
                k = int(t[0] // 60) % len(FST4WAV); i0 = (np.mod(t, 60.0) * 12000).astype(int) % (60 * 12000)
                x = x + FST4WAV[k][i0] * np.exp(2j * np.pi * (w_off - 1500.0) * t) * noise * 150
            if ft8:
                i15 = np.mod(t, 15.0); k = (np.floor(t / 15.0).astype(int)) % len(ft8)
                idx = np.clip((i15 * RATE).astype(int), 0, 15 * RATE - 1)
                x = x + np.array([ft8[k[j]][idx[j]] for j in range(FR)]) * noise * 30
            for ci, (key, off, dot, lvl) in enumerate(CWS):
                el = (np.mod(t, len(key) * dot) / dot).astype(int)
                ph = ph_cw[ci] + 2 * np.pi * off * RATE * np.arange(1, FR + 1) / RATE; ph_cw[ci] = ph[-1] % (2 * np.pi)
                x = x + key[el] * noise * lvl * np.exp(1j * ph)
            n0 += FR
            q = np.empty(2 * FR); q[0::2] = x.real; q[1::2] = x.imag
            q = np.clip(np.round(q * 32767), -32768, 32767).astype("<i2" if state["le"] else ">i2")
            flags = 0x08 | (0x80 if state["le"] else 0)
            hdr = b"SND" + bytes([flags]) + struct.pack("<I", seq) + struct.pack(">H", 1000) + bytes([255, 0]) + struct.pack("<II", 0, 0)
            seq = (seq + 1) & 0xFFFFFFFF
            c.sendall(frame(2, hdr + q.tobytes()))
            if args.drop_after and time.time() - t_conn > args.drop_after:
                print("[%d] dropping (test)" % num, flush=True); break
    except (BrokenPipeError, ConnectionResetError, OSError):
        pass
    finally:
        state["quit"] = True
        with lock: busy[0] -= 1
        try: c.close()
        except Exception: pass
        print("[%d] closed" % num, flush=True)

s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("0.0.0.0", args.port)); s.listen(16)
print("kiwisim on port %d, %d Hz IQ, %d channels%s" % (args.port, RATE, args.channels, ", password set" if args.password else ""), flush=True)
num = 0
while True:
    c, a = s.accept(); num += 1
    c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    threading.Thread(target=client, args=(c, a, num), daemon=True).start()
