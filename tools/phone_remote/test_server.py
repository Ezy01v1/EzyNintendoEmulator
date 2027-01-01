"""python tools/phone_remote/test_server.py: the server between a page and an emulator that are not real."""
import asyncio
import socket
import struct
import unittest

from aiohttp import WSServerHandshakeError
from aiohttp.test_utils import TestClient, TestServer

import server


class Messages(unittest.TestCase):
    def test_a_message_is_packed_for_the_emulator(self):
        packed = server.pack({"n": 7, "b": 0x0100, "a": [-1, 0.5, 0]})
        self.assertEqual(len(packed), 24)
        self.assertEqual(struct.unpack("<4sIHH3f", packed), (b"EZP1", 7, 0x0100, 0, -1.0, 0.5, 0.0))

    def test_a_wrong_message_is_left_out(self):
        for wrong in ({}, {"n": 1, "b": 0}, {"n": 1, "b": 0, "a": [0, 1]}, {"n": 1, "b": 0, "a": [0, 0, float("nan")]},
                      {"n": "x", "b": 0, "a": [0, 0, 1]}, {"n": 1, "b": 0, "a": None}, {"n": 1, "b": 0, "a": [0, 0, 1e9]}):
            self.assertIsNone(server.pack(wrong), wrong)

    def test_an_answer_is_read(self):
        self.assertEqual(server.unpack(b"EZR1\x04\x03\x02\x01\x01"), {"e": 0x01020304, "r": 1})
        self.assertIsNone(server.unpack(b"EZR1"))


class Bridge(unittest.TestCase):
    def test_a_phone_that_comes_back_gets_its_port_again(self):
        state, ports, made = "device", set(), []

        def adb(*order):
            if order == ("devices",):
                return "List of devices attached\n" + (f"ABC\t{state}\n" if state else "")
            self.assertEqual(order[:3], ("-s", "ABC", "reverse"))
            if order[3] == "--list":
                return "".join(f"UsbFfs {port} {port}\n" for port in ports)
            made.append(order[3:])
            ports.add(order[3])
            return ""

        bridge = server.Bridge(8080, adb)
        bridge.look()
        bridge.look()
        self.assertEqual(made, [("tcp:8080", "tcp:8080")])
        for state in ("", "unauthorized"):
            bridge.look()
        self.assertEqual(len(made), 1)
        state = "device"
        ports.clear()
        bridge.look()
        self.assertEqual(len(made), 2)


class Passing(unittest.IsolatedAsyncioTestCase):
    loop_factory = server.LOOP

    async def asyncSetUp(self):
        self.emulator = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.emulator.bind(("127.0.0.1", 0))
        self.emulator.setblocking(False)
        self.addCleanup(self.emulator.close)
        self.client = TestClient(TestServer(server.application(self.emulator.getsockname())))
        await self.client.start_server()
        self.addAsyncCleanup(self.client.close)
        self.origin = f"http://{self.client.host}:{self.client.port}"

    async def test_to_the_emulator_and_back(self):
        phone = await self.client.ws_connect("/ws", headers={"Origin": self.origin})
        await phone.send_str("not a message")
        await phone.send_json({"n": 3, "b": 2, "a": [0, 0, 1]})
        data, sender = await asyncio.wait_for(asyncio.get_running_loop().sock_recvfrom(self.emulator, 64), 5)
        self.assertEqual(data, server.pack({"n": 3, "b": 2, "a": [0, 0, 1]}))
        self.assertEqual(await phone.receive_json(timeout=5), {"p": 3})
        self.emulator.sendto(b"EZR1\x03\x00\x00\x00\x01", sender)
        self.assertEqual(await phone.receive_json(timeout=5), {"e": 3, "r": 1})

    async def test_the_game_may_be_opened_later(self):
        port = self.emulator.getsockname()[1]
        self.emulator.close()
        phone = await self.client.ws_connect("/ws", headers={"Origin": self.origin})
        for number in range(1, 6):
            await phone.send_json({"n": number, "b": 0, "a": [0, 0, 1]})
            self.assertEqual(await phone.receive_json(timeout=5), {"p": number})
            await asyncio.sleep(0.02)
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as late:
            late.bind(("127.0.0.1", port))
            late.setblocking(False)
            await phone.send_json({"n": 9, "b": 0, "a": [0, 0, 1]})
            _, sender = await asyncio.wait_for(asyncio.get_running_loop().sock_recvfrom(late, 64), 5)
            self.assertEqual(await phone.receive_json(timeout=5), {"p": 9})
            late.sendto(b"EZR1\x09\x00\x00\x00\x00", sender)
            self.assertEqual(await phone.receive_json(timeout=5), {"e": 9, "r": 0})

    async def test_another_site_is_refused(self):
        with self.assertRaises(WSServerHandshakeError):
            await self.client.ws_connect("/ws", headers={"Origin": "http://example.com"})

    async def test_the_page_is_served(self):
        self.assertEqual((await self.client.get("/")).status, 200)


if __name__ == "__main__":
    unittest.main()
