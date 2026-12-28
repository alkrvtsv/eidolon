import asyncio
import json
import logging
import secrets
import websockets
from websockets.exceptions import ConnectionClosed

logging.basicConfig(level=logging.INFO, format="%(asctime)s [%(levelname)s] %(message)s")

PROTOCOL_VERSION = 1
STREAM_PROFILE = "hevc-opus-input-v2"


def uses_supported_version(message):
    version = message.get("version")
    return type(version) is int and version == PROTOCOL_VERSION


class Signaling:
    def __init__(self):
        self.lock = asyncio.Lock()
        self.clients = {}
        self.session_id = None

    @staticmethod
    async def send(websocket, message):
        try:
            await asyncio.wait_for(websocket.send(json.dumps(message)), websocket.ping_timeout)
            return True
        except ConnectionClosed:
            return False
        except TimeoutError:
            await websocket.close(code=1011, reason="Signaling send timed out")
            return False

    def session_message(self, message_type):
        return {"type": message_type, "version": PROTOCOL_VERSION, "sessionId": self.session_id}

    async def end_session(self):
        if self.session_id is None:
            return

        message = self.session_message("end_session")
        self.session_id = None
        for websocket in self.clients.values():
            await self.send(websocket, message)

    async def start_session(self):
        if "host" not in self.clients or "client" not in self.clients:
            return

        self.session_id = secrets.token_hex(16)
        message = self.session_message("start_session")
        message["profile"] = STREAM_PROFILE
        if not await self.send(self.clients["client"], message) or not await self.send(self.clients["host"], message):
            await self.end_session()

    async def route(self, role, data):
        if self.session_id is None or not uses_supported_version(data) or data.get("sessionId") != self.session_id:
            return

        message_type = data.get("type")
        if message_type == "restart" and role == "client":
            await self.end_session()
            await self.start_session()
            return

        if message_type == "ice_candidate":
            fields = ("candidate", "sdpMid")
        elif (message_type == "offer" and role == "host") or (message_type == "answer" and role == "client"):
            fields = ("sdp",)
        else:
            return

        if any(not isinstance(data.get(field), str) for field in fields) or not data[fields[0]]:
            return

        message = self.session_message(message_type)
        message.update((field, data[field]) for field in fields)
        target = self.clients["client" if role == "host" else "host"]
        if not await self.send(target, message):
            await self.end_session()

    async def handle(self, websocket):
        role = None
        try:
            async for message in websocket:
                try:
                    data = json.loads(message)
                except (ValueError, RecursionError):
                    continue
                if not isinstance(data, dict):
                    continue

                async with self.lock:
                    if role is None:
                        if data.get("type") != "register":
                            continue
                        requested_role = data.get("role")
                        if (requested_role not in ("host", "client") or not uses_supported_version(data) or
                                data.get("profile") != STREAM_PROFILE):
                            await self.send(websocket, {"type": "protocol_error", "version": PROTOCOL_VERSION,
                                                        "profile": STREAM_PROFILE})
                            return

                        # A reconnect must not evict a live peer. Returning closes only
                        # this socket; the caller can retry once the old handler exits.
                        if requested_role in self.clients:
                            logging.info("Role already in use: %s", requested_role)
                            return
                        role = requested_role
                        self.clients[role] = websocket
                        logging.info("Registered: %s", role)
                        await self.start_session()
                    elif self.clients.get(role) is websocket:
                        await self.route(role, data)
        except ConnectionClosed:
            pass
        finally:
            async with self.lock:
                if role is not None and self.clients.get(role) is websocket:
                    del self.clients[role]
                    await self.end_session()
                    logging.info("Disconnected: %s", role)

KEEPALIVE = dict(ping_interval=2, ping_timeout=4, close_timeout=1)


async def main():
    signaling = Signaling()
    async with websockets.serve(signaling.handle, "0.0.0.0", 8080, **KEEPALIVE):
        logging.info("Сигнальный сервер запущен на ws://0.0.0.0:8080")
        await asyncio.Future()

if __name__ == "__main__":
    asyncio.run(main())
