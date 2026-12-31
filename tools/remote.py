"""Read the log of, or update, an ESP32 over Wi-Fi.

Usage: python remote.py HOST log SECONDS OUTPUT_FILE
       python remote.py HOST update FIRMWARE_BIN

The board makes its own key and hands it to the first computer that asks. It is
kept in keys.json. To use another computer, hold the BOOT button for 3 s first.
"""
import hashlib
import json
import pathlib
import sys
import time
import urllib.error
import urllib.request

KEYS = pathlib.Path(__file__).parent.parent / "keys.json"
key = ""


def request(url, data=None, headers=None, timeout=5):
    req = urllib.request.Request(url, data=data, headers={"X-Token": key, **(headers or {})})
    return urllib.request.urlopen(req, timeout=timeout)


def load_key(host):
    global key
    with request(f"http://{host}/api/wifi") as reply:
        board = json.load(reply)["id"]
    keys = json.loads(KEYS.read_text()) if KEYS.exists() else {}
    key = keys.get(board, "")
    try:
        if key:
            # Is it still valid? Read the whole answer: closing early makes the board
            # reset the next connection.
            with request(f"http://{host}/log?from=0") as reply:
                reply.read()
            return
    except urllib.error.HTTPError as error:
        if error.code != 403:
            raise
    try:
        with request(f"http://{host}/pair", b"", {"X-Shiftling": "1"}) as reply:
            key = reply.read().decode()
    except urllib.error.HTTPError as error:
        sys.exit(error.read().decode().strip())
    KEYS.write_text(json.dumps({**keys, board: key}, indent=2))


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
    boundary = "shiftling-firmware"
    firmware = pathlib.Path(path).read_bytes()
    body = (
        f'--{boundary}\r\nContent-Disposition: form-data; name="firmware"; filename="firmware.bin"\r\n'
        "Content-Type: application/octet-stream\r\n\r\n"
    ).encode() + firmware + f"\r\n--{boundary}--\r\n".encode()
    headers = {"Content-Type": f"multipart/form-data; boundary={boundary}"}
    try:
        with request(f"http://{host}/update", body, headers, timeout=120) as reply:
            print(reply.read().decode().strip())
    except urllib.error.HTTPError as error:
        sys.exit(f"update refused: {error.code} {error.read().decode().strip()}")
    except OSError as error:  # the answer can get lost in the restart
        print(f"no answer ({error}), checking what is running")
    wanted, reached = hashlib.md5(firmware).hexdigest(), False
    end = time.monotonic() + 60
    while time.monotonic() < end:
        time.sleep(3)
        try:
            with request(f"http://{host}/api/wifi") as reply:
                running = json.load(reply).get("firmware")
        except OSError:
            continue
        reached = True
        if running == wanted:
            print("verified: the new firmware is running")
            return
    sys.exit("NOT updated: another firmware is running" if reached else "NOT verified: board not reachable")


load_key(sys.argv[1])
if sys.argv[2] == "log":
    follow_log(sys.argv[1], float(sys.argv[3]), sys.argv[4])
else:
    update(sys.argv[1], sys.argv[3])
