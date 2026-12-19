#!/usr/bin/env python3
"""Send a firmware image to the panel over the local network.

    scripts/flash.sh --ota          # the usual way in: builds, then runs this
    scripts/ota_push.py firmware.bin [--host 192.168.1.50]

The other end is src/lan_ota.cpp, which describes the protocol; change the two
together. Without --host the panel is found by broadcast. The password is in
.ota_password, made by the build (fav_bundle_prebuild.py).
"""
import argparse
import hashlib
import hmac
import os
import secrets
import socket
import sys
import time

PORT = 3232
CHUNK = 1408            # LAN_OTA_CHUNK in include/config.h
SLOT_BYTES = 0x640000   # app slot in default_16MB.csv
FIND_S = 30
QUIET_S = 60            # panel: up to ~25s to pause what it is doing, plus slack
STALL_S = 20
RETURN_S = 300          # restart, Wi-Fi (over a minute on a weak link), trial minute


def fail(msg):
    sys.exit("ota: " + msg)


def mac(password, text):
    return hmac.new(password.encode(), text.encode(), hashlib.sha256).hexdigest()


def encrypt(key, offset, data):
    stream = b"".join(hashlib.sha256(key + (i // 32).to_bytes(4, "big")).digest()
                      for i in range(offset, offset + len(data), 32))
    return (int.from_bytes(data, "big") ^ int.from_bytes(stream[:len(data)], "big")).to_bytes(len(data), "big")


class Panel:
    def __init__(self, addr, cnonce, pnonce, board, build):
        self.addr, self.cnonce, self.pnonce, self.board, self.build = addr, cnonce, pnonce, board, build


def find(udp, host, port, password, seconds, only=None):
    """Every panel that proves it knows the password. Stops soon after the first."""
    cnonce = secrets.token_hex(16)
    found, stranger = {}, False
    end, next_hello = time.time() + seconds, 0
    while time.time() < end:
        if time.time() >= next_hello:
            next_hello = time.time() + 1
            try:
                udp.sendto(f"SESP1 HELLO {cnonce}".encode(), (host, port))
            except OSError:
                pass   # network briefly down: keep trying until the deadline
        udp.settimeout(0.2)
        try:
            data, addr = udp.recvfrom(512)
        except OSError:
            continue
        body, _, tag = data.decode("ascii", "replace").rpartition(" ")
        f = body.split(" ")
        if len(f) != 6 or f[:3] != ["SESP1", "PANEL", cnonce] or (only and addr[0] != only):
            continue
        if not hmac.compare_digest(tag.encode(), mac(password, body).encode()):
            stranger = True
            continue
        if addr not in found:
            found[addr] = Panel(addr, cnonce, *f[3:])
            end = min(end, time.time() + 1.5)   # time for a second panel to speak up
    return list(found.values()), stranger


def check_image(image, panel, password):
    if not image or image[0] != 0xE9:
        fail("that is not an ESP32 firmware image")
    if len(image) > SLOT_BYTES:
        fail(f"the image is {len(image)} bytes; the panel has room for {SLOT_BYTES}")
    # A build without the updater or this password would be the last one to go
    # on without the cable; one for another board would not work at all.
    if f"SESP-LANOTA-BOARD={panel.board};".encode() not in image:
        fail(f"this build is not for that panel (board '{panel.board}'), or has no network updates in it")
    if password.encode() not in image:
        fail("this build has network updates turned off or another password: build again without CI set")


def connect(udp, srv, panel, image, password):
    """Offers the image. Returns the panel's connection, or None if none came."""
    offer = (f"SESP1 OFFER {panel.cnonce} {panel.pnonce} {srv.getsockname()[1]} "
             f"{len(image)} {hashlib.sha256(image).hexdigest()}")
    offer = f"{offer} {mac(password, offer)}".encode()

    # The panel tries an offer once, for up to LAN_OTA_CONNECT_MS.
    srv.settimeout(1)
    for _ in range(8):
        udp.sendto(offer, panel.addr)
        try:
            conn, peer = srv.accept()
        except socket.timeout:
            continue
        if peer[0] == panel.addr[0]:
            return conn
        conn.close()
    return None


def send(conn, panel, image, password):
    key = hmac.new(password.encode(), f"SESP1 KEY {panel.cnonce} {panel.pnonce}".encode(), hashlib.sha256).digest()
    with conn:
        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        conn.settimeout(QUIET_S)
        print("==> connected; the panel is pausing what it is doing")

        def reply():
            got = conn.recv(1)
            if got == b"E":
                why = b""
                conn.settimeout(2)
                try:
                    while more := conn.recv(200):
                        why += more
                        conn.shutdown(socket.SHUT_WR)   # got it: the panel may restart
                except OSError:
                    pass   # whatever arrived is the reason
                fail(f"the panel gave up: {why.decode(errors='replace')}. It keeps its current version.")
            return got

        t0, shown, sent_all = time.time(), -1, False
        try:
            for off in range(0, len(image), CHUNK):
                conn.sendall(encrypt(key, off, image[off:off + CHUNK]))
                if reply() != b"k":
                    fail("the panel closed the connection. It keeps its current version.")
                if off == 0:
                    conn.settimeout(STALL_S)
                    t0 = time.time()
                pct = min(100, (off + CHUNK) * 100 // len(image))
                if pct // 10 != shown:
                    shown = pct // 10
                    print(f"    {pct}%  {time.time() - t0:.0f}s", flush=True)
            sent_all = True
            if reply() != b"O":
                raise OSError("closed early")
            print(f"==> installed in {time.time() - t0:.0f}s")
        except OSError as e:
            if not sent_all:
                fail(f"the transfer broke off ({e}). The panel keeps its current version.")
            print("==> everything was sent, but the panel's confirmation did not arrive")


def confirm(udp, host, port, password, panel, build):
    """The panel answers again only once its new version has run for a minute."""
    print("==> restarting; waiting until the new version has run for a minute (Ctrl-C to skip)")
    back, _ = find(udp, host, port, password, RETURN_S, only=panel.addr[0])
    if not back:
        fail("the panel has not come back yet. Look at its screen; if it stays off the network, use the cable.")
    if back[0].build != build:
        fail("the panel is running its OLD version: the new one did not install, or crashed and was rolled back")
    if build == panel.build:
        print("==> the panel is back, running the same build as before")
    else:
        print("==> the panel is back and running the new version")


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap = argparse.ArgumentParser(description="Send firmware to the panel over the local network")
    ap.add_argument("image")
    ap.add_argument("--host", help="the panel's address, if it is not found by itself")
    ap.add_argument("--port", type=int, default=PORT)
    ap.add_argument("--password-file", default=os.path.join(root, ".ota_password"))
    ap.add_argument("--no-confirm", action="store_true", help="do not wait for the panel to come back")
    a = ap.parse_args()
    if not os.path.exists(a.password_file):
        fail(f"{a.password_file} is missing; build and flash once over USB first")
    with open(a.password_file) as f:
        password = f.read().strip()
    if not (16 <= len(password) <= 64 and password.isascii() and password.isalnum()):
        fail(f"{a.password_file} must hold 16-64 letters and digits")
    with open(a.image, "rb") as f:
        image = f.read()
    try:
        only = socket.gethostbyname(a.host) if a.host else None
    except OSError:
        fail(f"cannot find {a.host}")
    host = only or "255.255.255.255"

    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp, \
         socket.socket(socket.AF_INET, socket.SOCK_STREAM) as srv:
        udp.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        srv.bind(("", 0))
        srv.listen(1)
        print("==> looking for the panel")
        panels, stranger = find(udp, host, a.port, password, FIND_S, only)
        if not panels and stranger:
            fail("a panel answered, but its build has a different .ota_password. Use the cable once.")
        if not panels:
            fail("no answer. Is the panel on, on this network, and up for over a minute? "
                 "Try --ota <address>, or use the cable.")
        if len(panels) > 1:
            fail("several panels answered; pick one with --ota: " + ", ".join(p.addr[0] for p in panels))
        panel = panels[0]
        print(f"==> panel at {panel.addr[0]}, board {panel.board}")
        check_image(image, panel, password)
        for attempt in range(4):
            if attempt:
                print("==> it did not connect back; offering again")
                again, _ = find(udp, host, a.port, password, FIND_S, only=panel.addr[0])
                if not again:
                    fail("the panel stopped answering. Nothing was changed.")
                panel = again[0]
            conn = connect(udp, srv, panel, image, password)
            if conn:
                break
        else:
            fail("the panel answers but cannot connect back. Check this computer's firewall. Nothing was changed.")
        send(conn, panel, image, password)
        if not a.no_confirm:
            confirm(udp, host, a.port, password, panel, image[176:184].hex())   # app_elf_sha256


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        sys.exit("\nota: stopped")
