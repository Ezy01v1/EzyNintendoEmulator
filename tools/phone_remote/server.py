"""A phone as a Wii Remote for ezyemu: serves the page and passes what the phone does to the emulator.

The phone's browser only gives its movement to a safe page, and http://localhost is one: `adb reverse`
makes this computer's port the phone's own (see README.md). Nothing here is open to the network.
"""
import argparse
import asyncio
import json
import math
import os
import shutil
import struct
import subprocess
import threading
import time
from pathlib import Path

from aiohttp import WSMsgType, web

EMULATOR = ("127.0.0.1", 26761)  # PhoneRemote::kPort
EMULATOR_KEY = web.AppKey("emulator", tuple)
# Windows' own loop stops reading a UDP socket for good once a message finds no game listening.
LOOP = asyncio.SelectorEventLoop
PAGE = Path(__file__).parent / "index.html"


def pack(message):
    """What src/frontend/phone_remote.hpp reads, or None if the message is not right."""
    try:
        x, y, z = (float(v) for v in message["a"])
        number, buttons = int(message["n"]) & 0xFFFFFFFF, int(message["b"]) & 0xFFFF
    except (KeyError, TypeError, ValueError, OverflowError):
        return None
    if not all(math.isfinite(v) and abs(v) < 100 for v in (x, y, z)):
        return None
    return struct.pack("<4sIHH3f", b"EZP1", number, buttons, 0, x, y, z)


def unpack(answer):
    """The emulator's answer for the phone, or None."""
    if len(answer) != 9 or answer[:4] != b"EZR1":
        return None
    return {"e": struct.unpack_from("<I", answer, 4)[0], "r": answer[8]}


class Answers(asyncio.DatagramProtocol):
    def __init__(self, phone):
        self.phone = phone

    def datagram_received(self, data, addr):
        answer = unpack(data)
        if answer and not self.phone.closed:
            task = asyncio.ensure_future(say(self.phone, answer))
            task.add_done_callback(lambda done: done.exception())

    def error_received(self, exc):
        pass  # no game is listening yet


async def say(phone, message):
    try:
        await phone.send_str(json.dumps(message))
    except ConnectionError:
        pass


async def phone_socket(request):
    # Only our own page: another site open in the browser could reach localhost too.
    if request.headers.get("Origin") != f"http://{request.host}":
        raise web.HTTPForbidden()
    phone = web.WebSocketResponse(heartbeat=5)
    await phone.prepare(request)
    transport, _ = await asyncio.get_running_loop().create_datagram_endpoint(
        lambda: Answers(phone), remote_addr=request.app[EMULATOR_KEY])
    print("Celular conectado", flush=True)
    try:
        async for frame in phone:
            if frame.type != WSMsgType.TEXT:
                continue
            try:
                message = json.loads(frame.data)
            except ValueError:
                continue
            if not isinstance(message, dict):
                continue
            if "report" in message:
                print("Medida:", json.dumps(message["report"])[:300], flush=True)
            elif (packed := pack(message)) is not None:
                transport.sendto(packed)
                await say(phone, {"p": message["n"]})
    finally:
        transport.close()
        print("Celular desconectado", flush=True)
    return phone


async def page(request):
    return web.FileResponse(PAGE, headers={"Cache-Control": "no-store"})


def find_adb():
    """Android's adb: the one in PATH, or the SDK's. None without it."""
    sdk = Path(os.environ.get("LOCALAPPDATA", "")) / "Android/Sdk/platform-tools/adb.exe"
    return shutil.which("adb") or (str(sdk) if sdk.is_file() else None)


def run_adb(*order):
    try:
        return subprocess.run([find_adb(), *order], capture_output=True, text=True, timeout=10,
                              creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)).stdout
    except (OSError, subprocess.SubprocessError):
        return ""


class Bridge:
    """Gives every phone that adb sees this computer's port, and again each time it comes back."""

    def __init__(self, port, adb=run_adb):
        self.port, self.adb = f"tcp:{port}", adb

    def look(self):
        for line in self.adb("devices").splitlines()[1:]:
            phone, _, state = line.partition("\t")
            if state.strip() != "device" or self.port in self.adb("-s", phone, "reverse", "--list"):
                continue
            self.adb("-s", phone, "reverse", self.port, self.port)
            print(time.strftime("%H:%M:%S"), "Puente con el celular", flush=True)

    def keep(self):
        while True:
            self.look()
            time.sleep(1)


def application(emulator=EMULATOR):
    app = web.Application()
    app[EMULATOR_KEY] = emulator
    app.add_routes([web.get("/", page), web.get("/ws", phone_socket)])
    return app


if __name__ == "__main__":
    options = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    options.add_argument("--port", type=int, default=8080)
    port = options.parse_args().port
    if find_adb():
        threading.Thread(target=Bridge(port).keep, daemon=True).start()
    print(f"En el celular, conectado por adb: http://localhost:{port}", flush=True)
    web.run_app(application(), host="127.0.0.1", port=port, print=None, loop=LOOP())
