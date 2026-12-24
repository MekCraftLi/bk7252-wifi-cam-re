#!/usr/bin/env python3
"""RPC v1 host client for BK7252N camera firmware (UART1 / TCP / UDP)."""
from __future__ import annotations

import argparse
import hashlib
import hmac
import socket
import struct
import sys
import time
import zlib
from pathlib import Path

MAGIC = b"BK"
VER = 1
TYPE_REQ = 0
TYPE_RESP = 1
TYPE_EVENT = 2
TYPE_CHUNK = 3
FLAG_AUTH = 0x04
FLAG_DANGEROUS = 0x08

# Command IDs (match firmware/core/status.hpp RpcCmd).
CMD_PING = 0x0001
CMD_SYS_INFO = 0x0002
CMD_STATS_GET = 0x0003
CMD_LOG_PULL = 0x0004
CMD_LOG_SET_LEVEL = 0x0005
CMD_CRASH_GET = 0x0006
CMD_CRASH_CLEAR = 0x0007
CMD_MEM_PEEK = 0x0008
CMD_MEM_POKE = 0x0009
CMD_MEM_DUMP = 0x000A
CMD_SELFTEST_RUN = 0x000B
CMD_SAFE_MODE_SET = 0x000C
CMD_REBOOT = 0x00F0
CMD_FACTORY_RESET = 0x00F1

CMD_GET_NONCE = 0x0101
CMD_AUTH_LOGIN = 0x0102
CMD_CFG_GET = 0x0110
CMD_CFG_SET = 0x0111
CMD_CFG_SAVE = 0x0112

CMD_OTA_BEGIN = 0x0201
CMD_OTA_CHUNK = 0x0202
CMD_OTA_COMMIT = 0x0203
CMD_OTA_ABORT = 0x0204
CMD_OTA_STATUS = 0x0205
CMD_OTA_FROM_SD = 0x0206

CMD_GPIO_GET = 0x0301
CMD_GPIO_SET = 0x0302
CMD_ADC_READ = 0x0303
CMD_I2C_SCAN = 0x0310
CMD_I2C_REG_READ = 0x0311
CMD_I2C_REG_WRITE = 0x0312

CMD_CAM_INFO = 0x0401
CMD_CAM_CAPTURE = 0x0402
CMD_CAM_SET_PARAM = 0x0403
CMD_CAM_BUS_RESET = 0x0404

CMD_SD_INFO = 0x0501
CMD_SD_LIST = 0x0502
CMD_SD_READ_FILE = 0x0503
CMD_SD_DELETE = 0x0504
CMD_SD_CAPTURE = 0x0505
CMD_SD_WRITE_FILE = 0x0506

EVT_GPIO_CHANGE = 0x8001
EVT_SD_CHANGE = 0x8002
EVT_BATTERY_LOW = 0x8003
EVT_TRANSFER_DONE = 0x8010

CFG_KEYS = {
    "uart_baud": 0x01,
    "log_level": 0x02,
    "uart_mirror": 0x03,
    "auth_required": 0x04,
    "rpc_port": 0x05,
    "sta_timeout_s": 0x06,
    "battery_low_mv": 0x07,
    "sta_ssid": 0x10,
    "sta_psk": 0x11,
    "softap_psk": 0x12,
    "device_id": 0x13,
    "auth_key": 0x20,
}


def encode_frame(
    ftype: int,
    cmd: int,
    seq: int,
    payload: bytes = b"",
    *,
    dangerous: bool = False,
    auth_key: bytes | None = None,
    nonce: int = 0,
) -> bytes:
    flags = ftype & 0x03
    if dangerous:
        flags |= FLAG_DANGEROUS
    if auth_key:
        flags |= FLAG_AUTH
    hdr = struct.pack("<2sBBHHIHH", MAGIC, VER, flags, cmd, 0, seq, len(payload), 0)
    body = hdr + payload
    if auth_key:
        tag = hmac.new(auth_key, struct.pack("<I", nonce) + body, hashlib.sha256).digest()[:16]
        body += tag
    crc = zlib.crc32(body) & 0xFFFFFFFF
    return body + struct.pack("<I", crc)


class StreamDecoder:
    def __init__(self) -> None:
        self.buf = bytearray()

    def feed(self, data: bytes):
        self.buf.extend(data)
        while len(self.buf) >= 2:
            idx = self.buf.find(MAGIC)
            if idx < 0:
                del self.buf[:-1]
                return
            if idx > 0:
                del self.buf[:idx]
            if len(self.buf) < 16:
                return
            magic, ver, flags, cmd, status, seq, plen, res = struct.unpack_from("<2sBBHHIHH", self.buf, 0)
            if ver != VER or res != 0 or plen > 1024:
                del self.buf[:1]
                continue
            auth_len = 16 if (flags & FLAG_AUTH) else 0
            total = 16 + plen + auth_len + 4
            if len(self.buf) < total:
                return
            raw = bytes(self.buf[:total])
            crc_exp = struct.unpack_from("<I", raw, total - 4)[0]
            crc_act = zlib.crc32(raw[:-4]) & 0xFFFFFFFF
            if crc_act != crc_exp:
                del self.buf[:1]
                continue
            del self.buf[:total]
            yield (flags & 0x03, cmd, status, seq, raw[16:16 + plen])


class Transport:
    def __init__(self, args) -> None:
        self.args = args
        self.dec = StreamDecoder()
        self.ser = None
        self.sock = None
        self.seq = 1
        self.auth_key = bytes.fromhex(args.key_hex) if args.key_hex else None
        self.nonce = 0

    def open(self) -> None:
        if self.args.tcp:
            host, _, port_s = self.args.tcp.partition(":")
            port = int(port_s or "4242")
            self.sock = socket.create_connection((host, port), timeout=5.0)
            self.sock.settimeout(3.0)
            self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        elif self.args.uart:
            import serial
            self.ser = serial.Serial(
                self.args.uart, self.args.baud, timeout=0.2, write_timeout=2.0
            )
            time.sleep(0.05)
            self.ser.reset_input_buffer()
        else:
            raise SystemExit("specify --tcp HOST[:PORT] or --uart PORT")

    def close(self) -> None:
        if self.sock:
            self.sock.close()
        if self.ser:
            self.ser.close()

    def write(self, data: bytes) -> None:
        if self.sock:
            self.sock.sendall(data)
        else:
            self.ser.write(data)
            self.ser.flush()

    def read_some(self, timeout: float = 0.2) -> bytes:
        if self.sock:
            self.sock.settimeout(timeout)
            try:
                return self.sock.recv(2048)
            except socket.timeout:
                return b""
        else:
            self.ser.timeout = timeout
            return self.ser.read(1024)

    def call(
        self,
        cmd: int,
        payload: bytes = b"",
        *,
        ftype: int = TYPE_REQ,
        dangerous: bool = False,
        timeout: float = 5.0,
        want_chunks: bool = False,
    ):
        seq = self.seq
        self.seq += 1
        pkt = encode_frame(
            ftype, cmd, seq, payload,
            dangerous=dangerous,
            auth_key=self.auth_key,
            nonce=self.nonce,
        )
        self.write(pkt)
        deadline = time.monotonic() + timeout
        resp = None
        chunks = bytearray()
        done_evt = None
        while time.monotonic() < deadline:
            data = self.read_some(0.25)
            for rf_type, rf_cmd, rf_status, rf_seq, rf_pl in self.dec.feed(data):
                if rf_type == TYPE_EVENT:
                    if rf_cmd == EVT_TRANSFER_DONE:
                        done_evt = rf_pl
                elif rf_type == TYPE_CHUNK and rf_seq == seq and len(rf_pl) >= 16:
                    sid, tot, off, clen, cflags, _ = struct.unpack_from("<IIIHBB", rf_pl, 0)
                    chunks.extend(rf_pl[16:16 + clen])
                elif rf_type == TYPE_RESP and rf_cmd == cmd and rf_seq == seq:
                    resp = (rf_status, rf_pl)
                    if not want_chunks or rf_status != 0:
                        if want_chunks:
                            return resp, bytes(chunks), done_evt
                        return resp
            if want_chunks and resp is not None and done_evt is not None:
                return resp, bytes(chunks), done_evt
        if want_chunks:
            return resp, bytes(chunks), done_evt
        raise TimeoutError(f"timeout waiting for cmd 0x{cmd:04x} seq={seq}")

    def auth_handshake(self, verbose: bool = False) -> None:
        st, pl = self.call(CMD_GET_NONCE)
        if st != 0 or len(pl) != 4:
            raise SystemExit(f"GET_NONCE failed: 0x{st:04x}")
        self.nonce = struct.unpack("<I", pl)[0]
        if verbose:
            print(f"[*] nonce=0x{self.nonce:08x}")
        st, _ = self.call(CMD_AUTH_LOGIN)
        if st != 0:
            raise SystemExit(f"AUTH_LOGIN failed: 0x{st:04x}")
        if verbose:
            print("[+] AUTH_LOGIN OK")


def parse_sys_info(pl: bytes) -> dict:
    ver = pl[0:24].split(b"\x00", 1)[0].decode("ascii", "replace")
    uptime_ms, rst_reason, fail_cnt, safe_mode, ota_st, wmode, wconn, rssi_u, auth_req = struct.unpack_from(
        "<IIHBBBBBB", pl, 24
    )
    rssi = rssi_u - 256 if rssi_u >= 128 else rssi_u
    ip = pl[40:56].split(b"\x00", 1)[0].decode("ascii", "replace")
    mac = ":".join(f"{b:02x}" for b in pl[56:62])
    port, safe_flags, free_heap, dl_size = struct.unpack_from("<HIII", pl, 62)
    return {
        "ver": ver, "uptime_ms": uptime_ms, "reset_reason": f"0x{rst_reason:08x}",
        "fail_cnt": fail_cnt, "safe_mode": safe_mode, "ota_state": ota_st,
        "wifi_mode": {0: "IDLE", 1: "STA", 2: "SOFTAP"}.get(wmode, str(wmode)),
        "connected": wconn, "rssi": rssi, "auth_required": auth_req,
        "ip": ip, "mac_redacted": f"**:**:**:**:{mac[-5:]}", "port": port,
        "safe_flags": f"0x{safe_flags:x}", "free_heap": free_heap, "ota_dl_size": dl_size,
    }


def udp_discover(port: int, targets: list[str] | None = None, timeout: float = 2.0) -> None:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    s.settimeout(0.4)
    pkt = encode_frame(TYPE_REQ, CMD_SYS_INFO, 1)
    if not targets:
        targets = ["255.255.255.255"]
        try:
            for ip in socket.gethostbyname_ex(socket.gethostname())[2]:
                if ip.startswith("127."):
                    continue
                parts = ip.split(".")
                if len(parts) == 4:
                    targets.append(f"{parts[0]}.{parts[1]}.{parts[2]}.255")
        except Exception:
            pass
    for dst in dict.fromkeys(targets):
        try:
            s.sendto(pkt, (dst, port))
        except OSError:
            pass
    end = time.monotonic() + timeout
    found = set()
    while time.monotonic() < end:
        try:
            data, addr = s.recvfrom(2048)
        except socket.timeout:
            continue
        dec = StreamDecoder()
        for rf_type, rf_cmd, rf_status, rf_seq, rf_pl in dec.feed(data):
            if rf_type == TYPE_RESP and rf_cmd == CMD_SYS_INFO and rf_status == 0 and len(rf_pl) >= 76:
                if addr[0] not in found:
                    found.add(addr[0])
                    print(f"[+] {addr[0]}:{addr[1]} -> {parse_sys_info(rf_pl)}")
    if not found:
        print("[-] No devices responded to UDP discovery.")


def check_transfer(resp, data: bytes, evt) -> bool:
    crc_ok = False
    if evt is not None and len(evt) >= 12:
        _, tot, ecrc = struct.unpack_from("<III", evt, 0)
        acrc = zlib.crc32(data) & 0xFFFFFFFF
        crc_ok = (len(data) == tot and acrc == ecrc)
    return crc_ok


def main() -> int:
    ap = argparse.ArgumentParser(description="BK7252N RPC v1 host client")
    ap.add_argument("--tcp", help="HOST[:PORT]")
    ap.add_argument("--uart", help="Serial port (e.g. COM4 or /dev/ttyUSB0)")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--key-hex", help="Optional HMAC-SHA256 session key (hex)")
    ap.add_argument("--port", type=int, default=4243, help="UDP discovery port")
    ap.add_argument("--bcast", action="append", help="UDP discovery broadcast target")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("discover")
    sub.add_parser("ping")
    sub.add_parser("sys-info")
    sub.add_parser("stats")
    sub.add_parser("log-pull")
    sub.add_parser("crash-get")
    sub.add_parser("crash-clear")
    sub.add_parser("ota-status")
    p_sm = sub.add_parser("safe-mode")
    p_sm.add_argument("mode", nargs="?", choices=["on", "off", "status"], default="status")
    sub.add_parser("reboot")
    p_peek = sub.add_parser("peek")
    p_peek.add_argument("addr")
    p_cg = sub.add_parser("cfg-get")
    p_cg.add_argument("key", choices=sorted(CFG_KEYS))
    p_cs = sub.add_parser("cfg-set")
    p_cs.add_argument("key", choices=sorted(CFG_KEYS))
    p_cs.add_argument("value")
    sub.add_parser("cfg-save")
    p_ota = sub.add_parser("ota")
    p_ota.add_argument("file", type=Path)
    p_ota.add_argument("--chunk", type=int, default=512, help="Chunk size (<= 1008)")
    sub.add_parser("auth-login")

    p_gget = sub.add_parser("gpio-get")
    p_gget.add_argument("pin", type=lambda s: int(s, 0))
    p_gset = sub.add_parser("gpio-set")
    p_gset.add_argument("pin", type=lambda s: int(s, 0))
    p_gset.add_argument("level", type=lambda s: int(s, 0))
    p_adc = sub.add_parser("adc-read")
    p_adc.add_argument("ch", nargs="?", type=lambda s: int(s, 0), default=None)
    sub.add_parser("i2c-scan")
    p_ir = sub.add_parser("i2c-read")
    p_ir.add_argument("addr7", type=lambda s: int(s, 0))
    p_ir.add_argument("reg", type=lambda s: int(s, 0))
    p_iw = sub.add_parser("i2c-write")
    p_iw.add_argument("addr7", type=lambda s: int(s, 0))
    p_iw.add_argument("reg", type=lambda s: int(s, 0))
    p_iw.add_argument("val", type=lambda s: int(s, 0))

    sub.add_parser("cam-info")
    p_cp = sub.add_parser("cam-param")
    p_cp.add_argument("w", type=int)
    p_cp.add_argument("h", type=int)
    p_cp.add_argument("quality", type=int)
    p_cc = sub.add_parser("cam-capture")
    p_cc.add_argument("--out", required=True, type=Path)
    sub.add_parser("cam-reset")

    sub.add_parser("sd-info")
    p_sl = sub.add_parser("sd-list")
    p_sl.add_argument("dir", nargs="?", default="")
    p_sr = sub.add_parser("sd-read")
    p_sr.add_argument("path")
    p_sr.add_argument("--out", required=True, type=Path)
    p_sd = sub.add_parser("sd-delete")
    p_sd.add_argument("path")
    p_sc = sub.add_parser("sd-capture")
    p_sc.add_argument("path")
    p_sw = sub.add_parser("sd-write")
    p_sw.add_argument("path")
    p_sw.add_argument("--data", default="")
    p_sw.add_argument("--file", type=Path, default=None)
    p_os = sub.add_parser("ota-from-sd")
    p_os.add_argument("path", nargs="?", default="")

    args = ap.parse_args()
    if args.cmd == "discover":
        udp_discover(args.port, args.bcast)
        return 0

    t = Transport(args)
    t.open()
    try:
        if args.cmd == "auth-login":
            t.auth_handshake(verbose=True)
            print(f"[+] session nonce=0x{t.nonce:08x}")
            return 0
        if args.key_hex:
            t.auth_handshake()

        if args.cmd == "ping":
            st, pl = t.call(CMD_PING)
            if st == 0 and len(pl) >= 4:
                print(f"PING status=0x{st:04x} uptime_ms={struct.unpack('<I', pl)[0]}")
            else:
                print(f"PING status=0x{st:04x}")
        elif args.cmd == "sys-info":
            st, pl = t.call(CMD_SYS_INFO)
            print(f"status=0x{st:04x}", parse_sys_info(pl) if st == 0 and len(pl) >= 76 else pl.hex())
        elif args.cmd == "stats":
            st, pl = t.call(CMD_STATS_GET)
            if st == 0 and len(pl) >= 24:
                up, rst, heap, log_u, log_d, fc, sm = struct.unpack_from("<IIIIIHH", pl, 0)
                print(f"uptime_ms={up} rst=0x{rst:08x} heap={heap} log_used={log_u} log_drop={log_d} fail_cnt={fc} safe={sm}")
            else:
                print(f"status=0x{st:04x}")
        elif args.cmd == "log-pull":
            resp, data, evt = t.call(CMD_LOG_PULL, struct.pack("<II", 0, 8192), want_chunks=True, timeout=10.0)
            if resp is None:
                print("[-] LOG_PULL timeout")
                return 1
            print(f"status=0x{resp[0]:04x} bytes={len(data)}")
            if evt and len(evt) >= 12:
                _, tot, ecrc = struct.unpack_from("<III", evt, 0)
                acrc = zlib.crc32(data) & 0xFFFFFFFF
                print(f"EVT_TRANSFER_DONE total={tot} crc_ok={acrc == ecrc}")
            sys.stdout.write(data.decode("utf-8", "replace"))
            sys.stdout.flush()
        elif args.cmd == "crash-get":
            st, pl = t.call(CMD_CRASH_GET)
            if st != 0:
                print(f"status=0x{st:04x}")
            elif not pl or len(pl) < 32:
                print("No crash record stored.")
            else:
                magic, ver, et, up, lcmd, _ = struct.unpack_from("<4sHHIHH", pl, 0)
                pc, lr, sp, spsr = struct.unpack_from("<IIII", pl, 16)
                print(f"CRASH magic={magic!r} exc={et} up={up}ms last_cmd=0x{lcmd:04x} pc=0x{pc:08x} lr=0x{lr:08x} sp=0x{sp:08x} spsr=0x{spsr:08x}")
        elif args.cmd == "crash-clear":
            st, _ = t.call(CMD_CRASH_CLEAR)
            print(f"CRASH_CLEAR status=0x{st:04x}")
        elif args.cmd == "peek":
            addr = int(args.addr, 0)
            st, pl = t.call(CMD_MEM_PEEK, struct.pack("<I", addr))
            if st == 0 and len(pl) >= 8:
                a, v = struct.unpack("<II", pl)
                print(f"[0x{a:08x}] = 0x{v:08x}")
            else:
                print(f"PEEK failed: 0x{st:04x}")
        elif args.cmd == "cfg-get":
            k = CFG_KEYS[args.key]
            st, pl = t.call(CMD_CFG_GET, bytes([k]))
            print(f"status=0x{st:04x} val={pl[1:]!r}")
        elif args.cmd == "cfg-set":
            k = CFG_KEYS[args.key]
            if args.key in ("uart_baud",):
                v = struct.pack("<I", int(args.value, 0))
            elif args.key in ("rpc_port", "sta_timeout_s", "battery_low_mv"):
                v = struct.pack("<H", int(args.value, 0))
            elif args.key in ("log_level", "uart_mirror", "auth_required"):
                v = bytes([int(args.value, 0)])
            elif args.key == "auth_key":
                v = bytes.fromhex(args.value)
            else:
                v = args.value.encode("utf-8")
            st, _ = t.call(CMD_CFG_SET, bytes([k]) + v, dangerous=True)
            print(f"CFG_SET status=0x{st:04x}")
        elif args.cmd == "cfg-save":
            st, _ = t.call(CMD_CFG_SAVE, dangerous=True)
            print(f"CFG_SAVE status=0x{st:04x}")
        elif args.cmd == "ota-status":
            st, pl = t.call(CMD_OTA_STATUS)
            if st == 0 and len(pl) >= 44:
                ost, bst, sm, _, tot, wr, err, dlsz = struct.unpack_from("<BBBBIIII", pl, 0)
                ver = pl[20:44].split(b"\x00", 1)[0].decode("ascii", "replace")
                print(f"ota_st={ost} boot_ota_st={bst} safe={sm} written={wr}/{tot} err={err} dl_max={dlsz} ver={ver}")
            else:
                print(f"status=0x{st:04x}")
        elif args.cmd == "safe-mode":
            act = {"off": 0, "on": 1, "status": 2}[args.mode]
            st, pl = t.call(CMD_SAFE_MODE_SET, bytes([act]))
            if st == 0 and len(pl) >= 5:
                sm, flags = struct.unpack_from("<BI", pl, 0)
                print(f"SAFE_MODE safe_mode={sm} flags=0x{flags:x}")
            else:
                print(f"status=0x{st:04x}")
        elif args.cmd == "reboot":
            st, _ = t.call(CMD_REBOOT, dangerous=True)
            print(f"REBOOT status=0x{st:04x}")
        elif args.cmd == "ota":
            blob = args.file.read_bytes()
            sha = hashlib.sha256(blob).digest()
            chunk_sz = min(max(args.chunk, 64), 1008)
            print(f"[*] OTA_BEGIN {len(blob)} B (sha256={sha.hex()[:16]}...)")
            st, pl = t.call(CMD_OTA_BEGIN, struct.pack("<I", len(blob)) + sha, dangerous=True, timeout=25.0)
            if st != 0:
                print(f"[-] OTA_BEGIN failed: 0x{st:04x}")
                return 1
            sid = int(time.time()) & 0xFFFFFFFF
            off = 0
            t0 = time.monotonic()
            while off < len(blob):
                part = blob[off:off + chunk_sz]
                cflags = (1 if off == 0 else 0) | (2 if off + len(part) == len(blob) else 0)
                cpl = struct.pack("<IIIHBB", sid, len(blob), off, len(part), cflags, 0) + part
                st, _ = t.call(CMD_OTA_CHUNK, cpl, ftype=TYPE_CHUNK, dangerous=True, timeout=10.0)
                if st != 0:
                    print(f"[-] OTA_CHUNK @ {off} failed: 0x{st:04x}")
                    t.call(CMD_OTA_ABORT)
                    return 1
                off += len(part)
                if (off % (32 * 1024) < chunk_sz) or off == len(blob):
                    dt = time.monotonic() - t0
                    print(f"    {off}/{len(blob)} B ({off*100/len(blob):.1f}%) {off/1024/max(dt,0.01):.1f} KiB/s")
            print("[*] OTA_COMMIT...")
            st, pl = t.call(CMD_OTA_COMMIT, dangerous=True, timeout=20.0)
            if st != 0:
                err = struct.unpack("<I", pl)[0] if len(pl) == 4 else -1
                print(f"[-] OTA_COMMIT failed: 0x{st:04x} (last_err={err})")
                return 1
            ver = pl.split(b"\x00", 1)[0].decode("ascii", "replace")
            print(f"[+] OTA_COMMIT OK! Target version={ver}. Device is rebooting into bootloader upgrade...")
        elif args.cmd == "gpio-get":
            st, pl = t.call(CMD_GPIO_GET, bytes([args.pin]))
            if st == 0 and len(pl) >= 2:
                print(f"GPIO{pl[0]} = {pl[1]}")
            else:
                print(f"status=0x{st:04x}")
        elif args.cmd == "gpio-set":
            st, _ = t.call(CMD_GPIO_SET, bytes([args.pin, args.level]))
            print(f"GPIO_SET status=0x{st:04x}")
        elif args.cmd == "adc-read":
            payload = b"" if args.ch is None else bytes([args.ch])
            st, pl = t.call(CMD_ADC_READ, payload)
            if st == 0 and len(pl) >= 8:
                mv, raw, ch, valid, _ = struct.unpack_from("<HHBBH", pl, 0)
                print(f"ADC ch={ch} raw={raw} mv={mv} valid={valid}")
            else:
                print(f"status=0x{st:04x}")
        elif args.cmd == "i2c-scan":
            st, pl = t.call(CMD_I2C_SCAN)
            if st == 0 and len(pl) >= 1:
                cnt = pl[0]
                addrs = [f"0x{a:02x}" for a in pl[1:1 + cnt]]
                print(f"I2C_SCAN found={cnt}" + ((" " + " ".join(addrs)) if addrs else ""))
            else:
                print(f"status=0x{st:04x}")
        elif args.cmd == "i2c-read":
            st, pl = t.call(CMD_I2C_REG_READ, bytes([args.addr7, args.reg]))
            if st == 0 and len(pl) >= 3:
                print(f"I2C[0x{pl[0]:02x}] reg 0x{pl[1]:02x} = 0x{pl[2]:02x}")
            else:
                print(f"status=0x{st:04x}")
        elif args.cmd == "i2c-write":
            st, _ = t.call(CMD_I2C_REG_WRITE, bytes([args.addr7, args.reg, args.val]))
            print(f"I2C_WRITE status=0x{st:04x}")
        elif args.cmd == "cam-info":
            st, pl = t.call(CMD_CAM_INFO)
            if st == 0 and len(pl) >= 16:
                chip, addr, det, w, h, fmt, maxb = struct.unpack_from("<HBBHHB3xI", pl, 0)
                print(f"CAM chip_id=0x{chip:04x} i2c=0x{addr:02x} detected={det} {w}x{h} fmt={fmt} max={maxb}")
            else:
                print(f"status=0x{st:04x}")
        elif args.cmd == "cam-param":
            payload = struct.pack("<HHH", args.w, args.h, args.quality)
            st, _ = t.call(CMD_CAM_SET_PARAM, payload)
            print(f"CAM_SET_PARAM status=0x{st:04x}")
        elif args.cmd == "cam-capture":
            resp, data, evt = t.call(CMD_CAM_CAPTURE, want_chunks=True, timeout=15.0)
            if resp is None or resp[0] != 0:
                print(f"[-] CAM_CAPTURE failed: 0x{resp[0] if resp else 0xFFFF:04x}")
                return 1
            if len(resp[1]) >= 28:
                sid, size, w, h, fmt, ts, ecrc = struct.unpack_from("<7I", resp[1], 0)
                args.out.write_bytes(data)
                crc_ok = check_transfer(resp, data, evt)
                print(f"[+] CAM_CAPTURE {w}x{h} fmt={fmt} bytes={len(data)}/{size} crc=0x{ecrc:08x} crc_ok={crc_ok} saved={args.out}")
            else:
                print(f"[-] CAM_CAPTURE short response ({len(resp[1])} B)")
                return 1
        elif args.cmd == "cam-reset":
            st, _ = t.call(CMD_CAM_BUS_RESET)
            print(f"CAM_BUS_RESET status=0x{st:04x}")
        elif args.cmd == "sd-info":
            st, pl = t.call(CMD_SD_INFO)
            if st == 0 and len(pl) >= 12:
                mounted, ctype, _, cap, free = struct.unpack_from("<BBHII", pl, 0)
                print(f"SD mounted={mounted} type={ctype} capacity={cap} free={free}")
            else:
                print(f"status=0x{st:04x}")
        elif args.cmd == "sd-list":
            payload = args.dir.encode("utf-8") if args.dir else b""
            st, pl = t.call(CMD_SD_LIST, payload)
            if st == 0 and len(pl) >= 2:
                cnt = struct.unpack_from("<H", pl, 0)[0]
                pos = 2
                print(f"SD_LIST count={cnt}")
                for _ in range(cnt):
                    if pos + 72 > len(pl):
                        break
                    name_b, size, is_dir = struct.unpack_from("<64sIB3x", pl, pos)
                    name = name_b.split(b"\x00", 1)[0].decode("utf-8", "replace")
                    print(f"  {'D' if is_dir else 'F'} {size:8d} {name}")
                    pos += 72
            else:
                print(f"status=0x{st:04x}")
        elif args.cmd == "sd-read":
            resp, data, evt = t.call(CMD_SD_READ_FILE, args.path.encode("utf-8"),
                                     want_chunks=True, timeout=20.0)
            if resp is None or resp[0] != 0:
                print(f"[-] SD_READ failed: 0x{resp[0] if resp else 0xFFFF:04x}")
                return 1
            args.out.write_bytes(data)
            crc_ok = check_transfer(resp, data, evt)
            print(f"[+] SD_READ bytes={len(data)} crc_ok={crc_ok} saved={args.out}")
        elif args.cmd == "sd-delete":
            st, _ = t.call(CMD_SD_DELETE, args.path.encode("utf-8"))
            print(f"SD_DELETE status=0x{st:04x}")
        elif args.cmd == "sd-capture":
            st, pl = t.call(CMD_SD_CAPTURE, args.path.encode("utf-8"), timeout=15.0)
            if st == 0 and len(pl) >= 88:
                w, h, fmt, size, crc, ts, path_b = struct.unpack_from("<IIIIII64s", pl, 0)
                path = path_b.split(b"\x00", 1)[0].decode("utf-8", "replace")
                print(f"[+] SD_CAPTURE path={path} {w}x{h} fmt={fmt} bytes={size} crc=0x{crc:08x} ts={ts}")
            else:
                print(f"status=0x{st:04x}")
        elif args.cmd == "sd-write":
            raw = args.file.read_bytes() if args.file else args.data.encode("utf-8")
            pl = args.path.encode("utf-8") + b"\x00" + raw
            st, rpl = t.call(CMD_SD_WRITE_FILE, pl, timeout=15.0)
            if st == 0 and len(rpl) >= 8:
                written, crc = struct.unpack_from("<II", rpl, 0)
                print(f"[+] SD_WRITE_FILE path={args.path} bytes={written} crc=0x{crc:08x}")
            else:
                print(f"status=0x{st:04x}")
        elif args.cmd == "ota-from-sd":
            payload = args.path.encode("utf-8") if args.path else b""
            st, pl = t.call(CMD_OTA_FROM_SD, payload, dangerous=True, timeout=120.0)
            if st != 0:
                err = struct.unpack("<I", pl)[0] if len(pl) == 4 else -1
                print(f"[-] OTA_FROM_SD failed: 0x{st:04x} (last_err={err})")
                return 1
            ver = pl.split(b"\x00", 1)[0].decode("ascii", "replace")
            print(f"[+] OTA_FROM_SD OK! Target version={ver}. Device is rebooting into bootloader upgrade...")
    finally:
        t.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
