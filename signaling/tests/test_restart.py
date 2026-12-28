import json
import unittest

from signaling.main import Signaling


class Peer:
    ping_timeout = 1

    def __init__(self):
        self.messages = []

    async def send(self, message):
        self.messages.append(json.loads(message))


class RestartTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.server = Signaling()
        self.server.clients = {"host": Peer(), "client": Peer()}
        await self.server.start_session()
        self.request = self.server.session_message("restart")

    async def test_restart_once_and_ignore_late_messages(self):
        previous = self.server.session_id
        await self.server.route("client", self.request)
        current = self.server.session_id
        self.assertIsNotNone(current)
        self.assertNotEqual(current, previous)
        await self.server.route("client", self.request)
        await self.server.route("host", dict(self.request, type="offer", sdp="stale"))
        self.assertEqual(self.server.session_id, current)
        for peer in self.server.clients.values():
            self.assertEqual(
                [(m["type"], m["sessionId"]) for m in peer.messages],
                [("start_session", previous), ("end_session", previous), ("start_session", current)],
            )

    async def test_no_restart_after_session_ends(self):
        await self.server.end_session()
        await self.server.route("client", self.request)
        self.assertIsNone(self.server.session_id)
        for peer in self.server.clients.values():
            self.assertEqual([m["type"] for m in peer.messages], ["start_session", "end_session"])
