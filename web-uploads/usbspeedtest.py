#!/usr/bin/env python3
"""
Raw USB write-throughput test -- bypasses the browser to tell us whether the
~5KB/s upload wall is the OS/USB-Serial-JTAG link itself or something in
Chrome's Web Serial. Just blasts bytes at the port and times how fast the OS
can push them to the device.

Run with a python3 that has pyserial (macOS system python3 does):
    /usr/bin/python3 web-uploads/usbspeedtest.py [/dev/cu.usbmodemXXXX]

IMPORTANT: close the Pixie browser tab first (it holds the serial port).
This opens with DTR/RTS low so it does NOT reset the device.
"""
import sys, time
try:
    import serial
except ImportError:
    sys.exit("pyserial missing -- use /usr/bin/python3")

PORT = sys.argv[1] if len(sys.argv) > 1 else "/dev/cu.usbmodem1101"
N = 200 * 1024   # 200KB

p = serial.Serial()
p.port = PORT
p.baudrate = 115200
p.dtr = False
p.rts = False
try:
    p.open()
except Exception as e:
    sys.exit(f"could not open {PORT}: {e}\n(close the Pixie browser tab first)")

time.sleep(0.2)
data = b"\x00" * N
t0 = time.time()
p.write(data)
p.flush()              # block until the OS has pushed every byte to the device
dt = time.time() - t0
p.close()

print(f"\n  raw USB write: {N} bytes in {dt:.2f}s = {N/1024/dt:.1f} KB/s\n")
print("  >100 KB/s -> the link is fine; the slowness is Chrome Web Serial.")
print("  ~5 KB/s   -> the OS<->USB-Serial-JTAG link itself is the wall.\n")
