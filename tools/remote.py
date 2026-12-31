"""Read the log of, or update, an ESP32 over Wi-Fi.

Usage: python remote.py HOST log SECONDS OUTPUT_FILE
       python remote.py HOST update FIRMWARE_BIN
"""
import pathlib
import re
import sys
import time
import urllib.error
import urllib.request

SECRETS = pathlib.Path(__file__).parent.parent / "include" / "secrets.h"
TOKEN = re.search(r'REMOTE_TOKEN\s+"([^"]+)"', SECRETS.read_text(encoding="utf-8")).group(1)


def request(url, data=None, headers=None, timeout=5):
    req = urllib.request.Request(url, data=data, headers={"X-Token": TOKEN, **(headers or {})})
    return urllib.request.urlopen(req, timeout=timeout)


def follow_log(host, seconds, path):
    end, offset = time.monotonic() + seconds, 0
    with open(path, "wb") as out:
        while time.monotonic() < end:
            try:
                with request(f"http://{host}/log?from={offset}") as reply:
                    data, offset = reply.read(), int(reply.headers["X-Next"])
            except urllib.error.HTTPError:
                raise
            except OSError as error:
                print(f"-- unreachable: {error}", file=sys.stderr, flush=True)
                time.sleep(2)
                continue
            out.write(data)
            out.flush()
            sys.stdout.write(data.decode("utf-8", errors="replace"))
            sys.stdout.flush()
            if not data:
                time.sleep(0.5)


def update(host, path):
    boundary = "roguebike-firmware"
    body = (
        f'--{boundary}\r\nContent-Disposition: form-data; name="firmware"; filename="firmware.bin"\r\n'
        "Content-Type: application/octet-stream\r\n\r\n"
    ).encode() + pathlib.Path(path).read_bytes() + f"\r\n--{boundary}--\r\n".encode()
    headers = {"Content-Type": f"multipart/form-data; boundary={boundary}"}
    with request(f"http://{host}/update", body, headers, timeout=120) as reply:
        print(reply.read().decode())


if sys.argv[2] == "log":
    follow_log(sys.argv[1], float(sys.argv[3]), sys.argv[4])
else:
    update(sys.argv[1], sys.argv[3])
