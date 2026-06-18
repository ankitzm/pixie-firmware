#!/usr/bin/env python3
"""
Firefly Serial Protocol (FSP) over pyserial -- the SERVER-SIDE uploader.

Chrome's Web Serial tops out ~5KB/s to the ESP32-C3 USB-Serial-JTAG, but raw
pyserial does ~245KB/s on the same link. So the server uploads clips to the
device over the serial port directly (50x faster) instead of the browser doing
it. Mirrors web-uploads/serial.js + cbor.js + stream.js.

Wire format (same as the device's taskUsbFunc): each FSP packet is framed
[lenHi][lenLo][packet]; a "message" = [32-byte SHA256(cbor)][cbor], chunked into
CMD_START_MESSAGE / CMD_CONTINUE_MESSAGE packets of <=506 payload bytes.
"""

import hashlib
import struct
import time

try:
    import serial
    from serial.tools import list_ports
except ImportError:
    serial = None
    list_ports = None

CMD_START_MESSAGE    = 0x06
CMD_CONTINUE_MESSAGE = 0x07
CMD_LOG              = 0x08
MAX_CHUNK_PAYLOAD    = 506


# ---- minimal CBOR (encode requests, decode replies) ------------------------

def _head(major, value, out):
    if value < 24:
        out.append((major << 5) | value)
    elif value < 0x100:
        out.append((major << 5) | 24); out.append(value)
    elif value < 0x10000:
        out.append((major << 5) | 25); out += struct.pack(">H", value)
    else:
        out.append((major << 5) | 26); out += struct.pack(">I", value)


def cbor_encode(obj, out=None):
    if out is None:
        out = bytearray()
    if isinstance(obj, bool):                 # (device can't read CBOR bools; avoid)
        raise ValueError("no booleans on the wire")
    if isinstance(obj, int):
        _head(0, obj, out)
    elif isinstance(obj, str):
        b = obj.encode(); _head(3, len(b), out); out += b
    elif isinstance(obj, (bytes, bytearray, memoryview)):
        b = bytes(obj); _head(2, len(b), out); out += b
    elif isinstance(obj, dict):
        _head(5, len(obj), out)
        for k, v in obj.items():
            cbor_encode(k, out); cbor_encode(v, out)
    elif isinstance(obj, (list, tuple)):
        _head(4, len(obj), out)
        for v in obj:
            cbor_encode(v, out)
    else:
        raise ValueError(f"cannot CBOR-encode {type(obj)}")
    return bytes(out)


def cbor_decode(buf):
    val, _ = _decode_at(buf, 0)
    return val


def _decode_at(buf, i):
    b = buf[i]; i += 1
    major, info = b >> 5, b & 0x1f
    if info < 24:
        n = info
    elif info == 24:
        n = buf[i]; i += 1
    elif info == 25:
        n = struct.unpack_from(">H", buf, i)[0]; i += 2
    elif info == 26:
        n = struct.unpack_from(">I", buf, i)[0]; i += 4
    else:
        n = struct.unpack_from(">Q", buf, i)[0]; i += 8
    if major == 0:
        return n, i
    if major == 1:
        return -1 - n, i
    if major == 2:
        return bytes(buf[i:i + n]), i + n
    if major == 3:
        return buf[i:i + n].decode("utf-8", "replace"), i + n
    if major == 4:
        out = []
        for _ in range(n):
            v, i = _decode_at(buf, i); out.append(v)
        return out, i
    if major == 5:
        out = {}
        for _ in range(n):
            k, i = _decode_at(buf, i); v, i = _decode_at(buf, i); out[k] = v
        return out, i
    if major == 7:
        return None, i
    raise ValueError(f"bad cbor major {major}")


# ---- connection ------------------------------------------------------------

class FspError(Exception):
    def __init__(self, message, code=None):
        super().__init__(message); self.code = code


def list_serial_ports():
    if not list_ports:
        return []
    out = []
    for p in list_ports.comports():
        # USB-Serial-JTAG shows up as a usbmodem/ACM device.
        out.append({"device": p.device, "desc": p.description or ""})
    return out


class SerialFsp:
    def __init__(self, port):
        if serial is None:
            raise FspError("pyserial not installed (use /usr/bin/python3)")
        self._next_id = 1
        # dtr/rts low so opening the port does NOT reset the C3.
        self.ser = serial.Serial()
        self.ser.port = port
        self.ser.baudrate = 115200
        self.ser.dtr = False
        self.ser.rts = False
        self.ser.timeout = 0.05
        self.ser.open()
        self.ser.reset_input_buffer()
        self._rxframe = bytearray()

    def close(self):
        try: self.ser.close()
        except Exception: pass

    def wait_ready(self, timeout=12.0):
        """Opening the USB-Serial-JTAG port resets the C3 (DTR), so it reboots;
        poll clipCaps within this one open until the Stream panel is ready."""
        deadline = time.time() + timeout
        last = None
        while time.time() < deadline:
            try:
                caps = self.call("clipCaps", {}, timeout=2.0)
                if isinstance(caps, dict) and caps.get("ready"):
                    return caps
                last = caps
            except FspError as e:
                last = str(e)
            time.sleep(0.3)
        raise FspError(f"device not ready after {timeout:.0f}s "
                       f"(open Stream on the Pixie?) last={last}")

    # Send one FSP RPC and await the reply (one message in flight).
    def call(self, method, params=None, timeout=20.0):
        mid = self._next_id
        self._next_id = self._next_id + 1 if self._next_id < 0x7fffffff else 1
        cbor = cbor_encode({"v": 1, "id": mid, "method": method,
                            "params": params or {}})
        message = hashlib.sha256(cbor).digest() + cbor

        # Build the whole framed byte stream and write it in one shot.
        wire = bytearray()
        off = 0
        while off < len(message):
            take = min(len(message) - off, MAX_CHUNK_PAYLOAD)
            pkt = bytearray(3 + take)
            if off == 0:
                pkt[0] = CMD_START_MESSAGE
                pkt[1] = (len(message) >> 8) & 0xff
                pkt[2] = len(message) & 0xff
            else:
                pkt[0] = CMD_CONTINUE_MESSAGE
                pkt[1] = (off >> 8) & 0xff
                pkt[2] = off & 0xff
            pkt[3:] = message[off:off + take]
            wire += struct.pack(">H", len(pkt)) + pkt
            off += take
        self.ser.write(wire)
        self.ser.flush()

        return self._await_reply(method, timeout)

    def _await_reply(self, method, timeout):
        deadline = time.time() + timeout
        rx = None  # {buf, length, offset}
        while time.time() < deadline:
            data = self.ser.read(4096)
            if data:
                self._rxframe += data
            # extract [len][packet] frames
            while len(self._rxframe) >= 2:
                ln = (self._rxframe[0] << 8) | self._rxframe[1]
                if ln == 0 or ln > 520:
                    del self._rxframe[:1]      # resync
                    continue
                if len(self._rxframe) < 2 + ln:
                    break
                pkt = bytes(self._rxframe[2:2 + ln])
                del self._rxframe[:2 + ln]
                cmd = pkt[0]
                if cmd == CMD_START_MESSAGE:
                    length = (pkt[1] << 8) | pkt[2]
                    rx = {"buf": bytearray(length), "length": length, "offset": 0}
                    payload = pkt[3:]
                    rx["buf"][0:len(payload)] = payload
                    rx["offset"] = len(payload)
                elif cmd == CMD_CONTINUE_MESSAGE and rx is not None:
                    o = (pkt[1] << 8) | pkt[2]
                    payload = pkt[3:]
                    rx["buf"][o:o + len(payload)] = payload
                    rx["offset"] = o + len(payload)
                # CMD_LOG / bare commands ignored
                if rx is not None and rx["offset"] >= rx["length"]:
                    reply = cbor_decode(bytes(rx["buf"][32:]))  # skip hash
                    rx = None
                    if isinstance(reply, dict) and reply.get("error"):
                        e = reply["error"]
                        raise FspError(e.get("message", "device error") if isinstance(e, dict) else "device error",
                                       e.get("code") if isinstance(e, dict) else None)
                    if isinstance(reply, dict) and "result" in reply:
                        return reply["result"]
                    return reply
        raise FspError(f"timed out waiting for '{method}' reply")


# ---- clip upload (mirrors stream.js Uploader) ------------------------------

def upload_pxd(port, pxd_bytes, frame_count, fps, chunk=12288, progress=None):
    """Upload a PXD2 package to the device over serial, fast. progress(done,total)."""
    conn = SerialFsp(port)
    try:
        caps = conn.wait_ready()   # port-open resets the C3; wait for it to boot
        part = caps.get("partBytes", 0)
        total = len(pxd_bytes)
        if part and total > part:
            raise FspError(f"clip {total} > partition {part}")
        chunk = min(int(caps.get("chunk") or chunk), 15360)   # device's max

        conn.call("clipBegin", {"frames": frame_count, "fps": fps, "bytes": total})

        off = 0
        while off < total:
            end = min(off + chunk, total)
            sl = pxd_bytes[off:end]
            if len(sl) & 3:                       # 4-byte align the last chunk
                sl = sl + b"\x00" * (4 - (len(sl) & 3))
            conn.call("clipChunk", {"off": off, "data": sl})
            off += len(sl)
            if progress:
                progress(min(off, total), total)

        conn.call("clipPlay", {}, timeout=60.0)   # may wipe old flash first
    finally:
        conn.close()
