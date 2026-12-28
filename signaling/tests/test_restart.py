import json
import unittest

from signaling.main import PROTOCOL_VERSION, STREAM_PROFILE, Signaling


class Peer:
    ping_timeout = 1

    def __init__(self):
        self.messages = []

    async def send(self, message):
        self.messages.append(json.loads(message))


class Registration(Peer):
    def __init__(self, role):
        super().__init__()
        self.role = role

    async def __aiter__(self):
        yield json.dumps({"type": "register", "role": self.role,
                          "version": PROTOCOL_VERSION, "profile": STREAM_PROFILE})


class RestartTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.server = Signaling()
        self.server.clients = {"host": Peer(), "client": Peer()}
        await self.server.start_session()
        self.request = self.server.session_message("restart")

    async def test_duplicate_registration_preserves_live_session(self):
        original = self.server.clients.copy()
        for role in original:
            duplicate = Registration(role)
            await self.server.handle(duplicate)
            self.assertEqual(self.server.clients, original)
            self.assertEqual(self.server.session_id, self.request["sessionId"])
            self.assertEqual(duplicate.messages, [])
        for peer in original.values():
            self.assertEqual(len(peer.messages), 1)

    async def test_rejoin_after_previous_connection_closed(self):
        await self.server.end_session()
        del self.server.clients["client"]
        replacement = Registration("client")
        await self.server.handle(replacement)
        self.assertEqual([m["type"] for m in replacement.messages], ["start_session"])
        self.assertNotEqual(replacement.messages[0]["sessionId"], self.request["sessionId"])
        self.assertEqual(list(self.server.clients), ["host"])
        notice = self.server.clients["host"].messages[-1]
        self.assertEqual(notice["type"], "end_session")
        self.assertEqual(notice["sessionId"], replacement.messages[0]["sessionId"])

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
