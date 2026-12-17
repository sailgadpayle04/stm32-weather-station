"""Control an ESP-01 (stock AT firmware) from the PC, through the STM32 or a USB adapter.

  python esp.py scan               list 2.4 GHz networks the ESP can see
  python esp.py join               connect to a hotspot (remembered by the ESP)
  python esp.py status             show connection and IP
  python esp.py weather LAT LON    fetch current weather over the ESP's Wi-Fi
  python esp.py place LAT LON NAME set the display's location (saved on the STM32)
  python esp.py refresh            update the display now
  python esp.py at "AT+GMR"        send any AT command
  python esp.py selftest           check the parsers, no hardware needed
"""
import getpass
import json
import re
import sys
import time

import serial

PORT = "COM3"  # Nucleo running stm32/main.c; the USB adapter was COM10
BAUD = 115200
HOST = "api.open-meteo.com"
JOIN_ERRORS = {"1": "timed out", "2": "wrong password", "3": "network not found", "4": "connection failed"}


def read_until(s, endings, timeout):
    buf, end = b"", time.time() + timeout
    while time.time() < end:
        buf += s.read(s.in_waiting or 1)
        if any(e in buf for e in endings):
            return buf
    raise SystemExit("ESP did not finish replying in %ss (check wiring/port)" % timeout)


def at(s, cmd, timeout=20, endings=(b"\r\nOK\r\n", b"\r\nERROR\r\n", b"\r\nFAIL\r\n")):
    s.reset_input_buffer()
    s.write(cmd.encode() + b"\r\n")
    reply = read_until(s, endings, timeout)
    return reply.split(b"\n", 1)[-1].decode(errors="replace").strip()  # first line is the echo


def quote(text):
    return '"' + re.sub(r'([\\",])', r"\\\1", text) + '"'


def ipd_payload(raw):
    """Join the data of every '+IPD,<len>:<data>' frame."""
    out, pos = b"", 0
    while m := re.compile(rb"\+IPD,(\d+):").search(raw, pos):
        pos = m.end() + int(m[1])
        out += raw[m.end():pos]
    return out


def http_json(raw):
    head, _, body = ipd_payload(raw).partition(b"\r\n\r\n")
    if b" 200 " not in head.split(b"\r\n")[0]:
        raise SystemExit("HTTP error: %r" % (head[:200] or raw[:200]))
    return json.loads(body)


def ssids(scan):
    """Visible network names, strongest first."""
    found = re.findall(r'\+CWLAP:\(\d+,"(.*)",(-?\d+),"', scan)
    return list(dict.fromkeys(n for n, rssi in sorted(found, key=lambda f: -int(f[1])) if n))


def join(s):
    # Picked from a scan, not typed: names are case-sensitive and can end in a space.
    names = ssids(at(s, "AT+CWLAP", 20))
    for i, name in enumerate(names, 1):
        print("%d. [%s]" % (i, name))
    choice = input("Hotspot number: ").strip()
    if not choice.isdecimal() or not 1 <= int(choice) <= len(names):
        raise SystemExit("Not in the list. Turn the hotspot on (2.4 GHz) and run join again.")
    ssid = names[int(choice) - 1]
    password = getpass.getpass("Password (hidden): ")
    print("%d characters entered." % len(password))
    if not 8 <= len(password) <= 63 or not all(" " <= c <= "~" for c in password):
        raise SystemExit("Password must be 8-63 plain characters. Type it instead of pasting.")
    reply = at(s, "AT+CWJAP_DEF=%s,%s" % (quote(ssid), quote(password)), 30)
    if not reply.endswith("OK"):
        code = re.search(r"\+CWJAP(?:_DEF)?:(\d)", reply)
        stage = ("Wi-Fi link was accepted, but no IP address was obtained" if "WIFI CONNECTED" in reply
                 else "Wi-Fi link was never accepted (password or security type)")
        raise SystemExit("Could not join: %s\n%s" % (JOIN_ERRORS.get(code and code[1], "unknown error"), stage))
    print("Connected.\n" + at(s, "AT+CIFSR"))


def weather(s, lat, lon):
    path = ("/v1/forecast?latitude=%.4f&longitude=%.4f&timezone=auto"
            "&current=temperature_2m,relative_humidity_2m,wind_speed_10m,weather_code" % (float(lat), float(lon)))
    # HTTP/1.0 so the server closes the socket and never uses chunked encoding.
    req = ("GET %s HTTP/1.0\r\nHost: %s\r\n\r\n" % (path, HOST)).encode()
    reply = at(s, 'AT+CIPSTART="TCP","%s",80' % HOST, 15)
    if not reply.endswith("OK"):
        raise SystemExit("No internet connection: " + reply)
    if ">" not in at(s, "AT+CIPSEND=%d" % len(req), endings=(b">", b"ERROR")):
        raise SystemExit("ESP refused to send")
    s.write(req)
    data = http_json(read_until(s, (b"CLOSED\r\n",), 15))
    for key, value in data["current"].items():
        if key != "interval":
            print("%-22s %s %s" % (key, value, data["current_units"][key]))


def selftest():
    body = b'{"a": 1}'
    page = b"HTTP/1.0 200 OK\r\nX: y\r\n\r\n" + body
    raw = b"SEND OK\r\n\r\n+IPD,10:" + page[:10] + b"\r\n+IPD,%d:" % len(page[10:]) + page[10:] + b"CLOSED\r\n"
    assert http_json(raw) == {"a": 1}
    assert ssids('+CWLAP:(3,"far",-80,"aa",1)\r\n+CWLAP:(3,"phone ",-38,"bb",11)') == ["phone ", "far"]
    assert quote('a,"b\\') == '"a\\,\\"b\\\\"'
    print("ok")


def main(args):
    cmd = args[0] if args else ""
    if cmd == "selftest":
        return selftest()
    if (cmd, len(args)) not in {("scan", 1), ("join", 1), ("status", 1), ("weather", 3), ("at", 2), ("place", 4), ("refresh", 1)}:
        raise SystemExit(__doc__)
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = PORT, BAUD, 0.2
    s.dtr = s.rts = False  # some adapters wire these to reset/boot
    with s:
        if cmd == "at":
            return print(at(s, args[1], 20))
        if cmd == "place":
            return print(at(s, "!place %.4f %.4f %s" % (float(args[1]), float(args[2]), args[3]), 60))
        if cmd == "refresh":
            return print(at(s, "!refresh", 60))
        if cmd in ("scan", "join"):
            at(s, "AT+CWMODE_DEF=1")  # client mode, saved to flash
        if cmd == "scan":
            print(at(s, "AT+CWLAP", 20))
        elif cmd == "join":
            join(s)
        elif cmd == "status":
            print(at(s, "AT+CWJAP?") + "\n" + at(s, "AT+CIFSR"))
        else:
            weather(s, args[1], args[2])


if __name__ == "__main__":
    main(sys.argv[1:])
