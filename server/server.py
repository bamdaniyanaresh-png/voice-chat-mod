#!/usr/bin/env python3
"""Tiny UDP relay for the voice chat mod.
Packets from a client are forwarded to every other client.
  client -> server : [type:1][payload]        type 0 = hello/keepalive, 1 = opus voice
  server -> client : [1][sender_id:2][opus]
Run:  python3 server.py [port]     (default UDP 24454)
"""
import asyncio, sys, time

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 24454
TIMEOUT = 10.0


class Relay(asyncio.DatagramProtocol):
    def __init__(self):
        self.clients = {}  # addr -> [id, last_seen]
        self.next_id = 1

    def connection_made(self, transport):
        self.transport = transport
        asyncio.get_event_loop().create_task(self.cleanup())
        print(f"Voice relay listening on UDP {PORT}")

    def register(self, addr):
        if addr not in self.clients:
            self.clients[addr] = [self.next_id, 0.0]
            print(f"+ {addr} -> id {self.next_id}")
            self.next_id = (self.next_id % 65535) + 1
        self.clients[addr][1] = time.time()
        return self.clients[addr][0]

    def datagram_received(self, data, addr):
        if not data or len(data) > 1500:
            return
        cid = self.register(addr)
        if data[0] != 1 or len(data) < 2:
            return
        out = b"\x01" + cid.to_bytes(2, "big") + data[1:]
        for other in self.clients:
            if other != addr:
                self.transport.sendto(out, other)

    async def cleanup(self):
        while True:
            await asyncio.sleep(5)
            now = time.time()
            for addr in [a for a, (_, t) in self.clients.items() if now - t > TIMEOUT]:
                print(f"- {addr} timed out")
                del self.clients[addr]


async def main():
    loop = asyncio.get_running_loop()
    await loop.create_datagram_endpoint(Relay, local_addr=("0.0.0.0", PORT))
    await asyncio.Event().wait()

asyncio.run(main())
