"""Log the ESP32's serial output to a file and the console.

Usage: python log_serial.py PORT SECONDS OUTPUT_FILE
"""
import sys
import time

import serial

port, seconds, path = sys.argv[1], float(sys.argv[2]), sys.argv[3]

link = serial.Serial()
link.port = port
link.baudrate = 115200
link.timeout = 0.5
link.dtr = False
link.rts = False
link.open()

# Pulse reset (EN is wired to RTS) so that every log starts at boot.
link.rts = True
time.sleep(0.1)
link.rts = False

end = time.monotonic() + seconds
with link, open(path, "w", encoding="utf-8") as out:
    while time.monotonic() < end:
        line = link.readline().decode("utf-8", errors="replace").rstrip()
        if line:
            out.write(line + "\n")
            out.flush()
            print(line, flush=True)
