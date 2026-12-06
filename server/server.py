#!/usr/bin/env python3
"""Tiny UDP relay for the voice chat mod, with rooms.
Only people in the SAME room hear each other.
  client -> server : [0][room name]   hello/keepalive (joins the room)
                     [1][opus]        voice
  server -> client : [1][sender_id:2][opus]
Run:  python3 server.py [port]     (default UDP 24454)
"""
import asyncio, sys, time

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 24454
TIMEOUT = 10.0


class Relay(asyncio.DatagramProtocol):
    def __init__(self):
        self.clients = {}  # addr -> {"id", "room", "seen"}
        self.rooms = {}    # room -> set(addr)

    def connection_made(self, transport):
        self.transport = transport
        asyncio.get_event_loop().create_task(self.cleanup())
        print(f"Voice relay listening on UDP {PORT}")

    def free_id(self, room):
        used = {self.clients[a]["id"] for a in self.rooms.get(room, ())}
        i = 1
        while i in used:
            i += 1
        return i

    def leave(self, addr):
        c = self.clients.pop(addr, None)
        if not c:
            return
        members = self.rooms.get(c["room"])
        if members:
            members.discard(addr)
            if not members:
                del self.rooms[c["room"]]
        print(f"- {addr} left room '{c['room']}'")

    def join(self, addr, room):
        c = self.clients.get(addr)
        if c and c["room"] == room:
            c["seen"] = time.time()
            return
        if c:
            self.leave(addr)
        cid = self.free_id(room)
        self.clients[addr] = {"id": cid, "room": room, "seen": time.time()}
        self.rooms.setdefault(room, set()).add(addr)
        print(f"+ {addr} joined room '{room}' as player {cid}")

    def datagram_received(self, data, addr):
        if not data or len(data) > 1500:
            return
        if data[0] == 2:
            print(f"[{addr[1]}] {data[1:121].decode('utf-8', 'ignore')}")
        elif data[0] == 0:
            room = data[1:33].decode("utf-8", "ignore").strip() or "default"
            self.join(addr, room)
        elif data[0] == 1 and len(data) > 1:
            c = self.clients.get(addr)
            if not c:
                return  # must say hello (with a room) first
            c["seen"] = time.time()
            out = b"\x01" + c["id"].to_bytes(2, "big") + data[1:]
            for other in list(self.rooms.get(c["room"], ())):
                if other != addr:
                    self.transport.sendto(out, other)

    async def cleanup(self):
        while True:
            await asyncio.sleep(5)
            now = time.time()
            for addr in [a for a, c in self.clients.items() if now - c["seen"] > TIMEOUT]:
                self.leave(addr)


async def main():
    loop = asyncio.get_running_loop()
    await loop.create_datagram_endpoint(Relay, local_addr=("0.0.0.0", PORT))
    await asyncio.Event().wait()

asyncio.run(main())
