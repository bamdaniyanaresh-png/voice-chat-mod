#!/usr/bin/env python3
"""UDP relay for the proximity voice chat mod.

Run:  python3 server.py [port] [range_in_blocks]     (defaults: 24454, 48)

Players in the same room are grouped. If both players have a position, the server only
forwards voice when they are in the same dimension and closer than <range>, and tells the
listener how loud the speaker should be (full volume up to NEAR blocks, fading to 0 at range).
If a position is missing (no game hook), voice is forwarded at full volume inside the room.

  client -> server : [0][room key]            hello / keepalive (joins the room)
                     [1][opus]                voice
                     [2][text]                status text (printed in this console)
                     [3][x f32][y f32][z f32][dimension u8]   position (little endian)
  server -> client : [1][sender id:2][volume:1][opus]   and   [4][player id:2][members:1]  (reply to hello)
"""
import asyncio, math, struct, sys, time

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 24454
RANGE = float(sys.argv[2]) if len(sys.argv) > 2 else 48.0
NEAR = 4.0           # full volume inside this distance
TIMEOUT = 10.0       # client removed after this many seconds of silence
POS_TIMEOUT = 2.0    # a position older than this is ignored
MAX_KEY = 48


def volume_byte(a, b, now):
    """0..255 loudness of speaker a for listener b."""
    if (a["pos"] and b["pos"]
            and now - a["pos_t"] < POS_TIMEOUT and now - b["pos_t"] < POS_TIMEOUT):
        ax, ay, az, adim = a["pos"]
        bx, by, bz, bdim = b["pos"]
        if adim != bdim:
            return 0
        d = math.sqrt((ax - bx) ** 2 + (ay - by) ** 2 + (az - bz) ** 2)
        if d >= RANGE:
            return 0
        if d <= NEAR:
            return 255
        t = 1.0 - (d - NEAR) / (RANGE - NEAR)
        return max(1, int(255 * t * t))
    return 255  # no position info: full volume inside the room


class Relay(asyncio.DatagramProtocol):
    def __init__(self):
        self.clients = {}  # addr -> {"id", "room", "seen", "pos", "pos_t"}
        self.rooms = {}    # room -> set(addr)

    def connection_made(self, transport):
        self.transport = transport
        asyncio.get_event_loop().create_task(self.cleanup())
        print(f"Voice relay listening on UDP {PORT} (range {RANGE:g} blocks)")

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
        self.clients[addr] = {"id": cid, "room": room, "seen": time.time(),
                              "pos": None, "pos_t": 0.0}
        self.rooms.setdefault(room, set()).add(addr)
        print(f"+ {addr} joined room '{room}' as player {cid}")

    def datagram_received(self, data, addr):
        if not data or len(data) > 1500:
            return
        kind = data[0]
        if kind == 2:
            print(f"[{addr[1]}] {data[1:121].decode('utf-8', 'ignore')}")
        elif kind == 0:
            room = data[1:1 + MAX_KEY].decode("utf-8", "ignore").strip() or "default"
            self.join(addr, room)
            c = self.clients[addr]
            members = len(self.rooms.get(c["room"], ()))
            # ack: [4][player id:2][members in room:1] -> the client knows it is connected
            self.transport.sendto(b"\x04" + c["id"].to_bytes(2, "big") + bytes([min(members, 255)]), addr)
        elif kind == 3 and len(data) >= 14:
            c = self.clients.get(addr)
            if c:
                x, y, z, dim = struct.unpack("<fffB", data[1:14])
                c["pos"] = (x, y, z, dim)
                c["pos_t"] = c["seen"] = time.time()
        elif kind == 1 and len(data) > 1:
            c = self.clients.get(addr)
            if not c:
                return  # must say hello (with a room) first
            now = time.time()
            c["seen"] = now
            head = b"\x01" + c["id"].to_bytes(2, "big")
            for other in list(self.rooms.get(c["room"], ())):
                if other == addr:
                    continue
                vol = volume_byte(c, self.clients[other], now)
                if vol > 0:
                    self.transport.sendto(head + bytes([vol]) + data[1:], other)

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

if __name__ == "__main__":
    asyncio.run(main())
