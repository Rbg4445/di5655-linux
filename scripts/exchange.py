#!/usr/bin/env python3
"""A telephone exchange for virtual DI5655 cards and simulated phones.

  exchange.py --modem 101=/tmp/101.sock --modem 102=/tmp/102.sock --phone 200

Each modem line is a unix socket for a QEMU started with
  -chardev socket,id=line,path=/tmp/101.sock,reconnect-ms=500
  -device di5655,chardev=line,exchange=on

A phone is operated from the keyboard:   200 call 101 | 200 answer | 200 hangup
It has no modem inside, so a call to or from it never gives a CONNECT.
--phone 200=BEHAVIOUR makes it act alone: busy, ignore, answer (picks up, hangs
up 2 s later) or callback (does not answer, calls back once the caller gives up).

The signals on the socket are described in qemu-device/di5655.c.
"""
import argparse
import asyncio
import os
import sys

ESC = 0xFF
MAX_BUFFER = 1 << 20


class Line:
    """One subscriber. States: idle, ringing, calling, talking, dead (off-hook
    without a call)."""

    def __init__(self, exchange, number):
        self.exchange = exchange
        self.number = number
        self.state = "idle"
        self.peer = None

    def log(self, text):
        print(f"[{self.number}] {text}", flush=True)

    def dial(self, number):
        target = self.exchange.get(number)
        if self.state != "idle":        # it started ringing meanwhile
            self.signal("busy")
        elif target is None or not target.plugged():
            self.log(f"dials {number or 'nothing'}: not in service")
            self.state = "dead"
            self.signal("ended")
        elif target.state != "idle" or target is self:
            self.log(f"dials {number}: busy")
            self.state = "dead"
            self.signal("busy")
        else:
            self.log(f"dials {number}: ringing")
            self.peer, target.peer = target, self
            self.state, target.state = "calling", "ringing"
            target.signal("ring")

    def answer(self):
        if self.state != "ringing":     # the caller has just given up
            self.state = "dead"
            self.signal("ended")
            return
        self.log(f"answers {self.peer.number}")
        self.state = self.peer.state = "talking"
        if isinstance(self, Modem) and isinstance(self.peer, Modem):
            self.signal("carrier")
            self.peer.signal("carrier")

    def on_hook(self):
        if self.state == "ringing":     # it was off-hook by mistake
            self.signal("ring")
            return
        if self.state != "idle":
            self.log("hangs up")
        self.leave()

    def leave(self):
        """End whatever this line is doing."""
        peer, self.peer, self.state = self.peer, None, "idle"
        if peer:
            peer.peer = None
            if peer.state == "ringing":
                peer.state = "idle"
                peer.signal("ring stops")
            else:
                peer.state = "dead"
                peer.signal("ended")


class Modem(Line):
    SIGNALS = {"ring": b"R", "ring stops": b"S", "carrier": b"C",
               "busy": b"B", "ended": b"N", "idle": b"I"}
    writer = None

    def plugged(self):
        return self.writer is not None

    def signal(self, name):
        if self.writer:
            self.writer.write(bytes([ESC]) + self.SIGNALS[name])

    async def serve(self, reader, writer):
        if self.writer:
            writer.close()
            return
        self.log("plugged in")
        self.writer = writer
        try:
            await self.receive(reader)
        except (ConnectionError, asyncio.TimeoutError):
            pass
        self.writer = None
        self.leave()
        self.log("unplugged")
        writer.close()

    async def receive(self, reader):
        escaped, number = False, None
        while chunk := await reader.read(4096):
            data = bytearray()
            for b in chunk:
                if number is not None:
                    if b == ord("\n"):
                        self.dial(number)
                        number = None
                    else:
                        number += chr(b)
                elif not escaped:
                    if b == ESC:
                        escaped = True
                    else:
                        data.append(b)
                else:
                    escaped = False
                    if b == ESC:
                        data.append(b)
                        continue
                    self.forward(data)
                    data.clear()
                    if b == ord("D"):
                        number = ""
                    elif b == ord("A"):
                        self.answer()
                    elif b == ord("H"):
                        self.signal("idle")
                        self.on_hook()
            self.forward(data)
            peer = self.peer
            if isinstance(peer, Modem) and peer.writer and \
                    peer.writer.transport.get_write_buffer_size() > MAX_BUFFER:
                await asyncio.wait_for(peer.writer.drain(), 30)

    def forward(self, data):
        if data and self.state == "talking" and isinstance(self.peer, Modem):
            self.peer.writer.write(bytes(data).replace(b"\xff", b"\xff\xff"))


class Phone(Line):
    def __init__(self, exchange, number, behaviour):
        super().__init__(exchange, number)
        self.behaviour = behaviour
        self.caller = None
        if behaviour == "busy":
            self.state = "dead"

    def plugged(self):
        return True

    def signal(self, name):
        self.log({"ring": "RING RING", "carrier": "modem noise"}
                 .get(name, name))
        later = asyncio.get_running_loop().call_later
        if name == "ring" and self.behaviour == "answer":
            later(1, self.answer)
            later(3, self.on_hook)
        elif name == "ring" and self.behaviour == "callback":
            self.caller = self.peer.number
        elif name == "ring stops" and self.behaviour == "callback":
            later(1, self.dial, self.caller)
        elif name in ("ended", "busy") and self.behaviour:
            later(1, self.on_hook)

    def command(self, words):
        if words[:1] == ["call"] and len(words) == 2 and self.state == "idle":
            self.dial(words[1])
        elif words == ["answer"] and self.state == "ringing":
            self.answer()
        elif words == ["hangup"] and self.state not in ("idle", "ringing"):
            self.on_hook()
        else:
            self.log(f"cannot do that now ({self.state})")


async def keyboard(exchange):
    reader = asyncio.StreamReader()
    await asyncio.get_running_loop().connect_read_pipe(
        lambda: asyncio.StreamReaderProtocol(reader), sys.stdin)
    while line := await reader.readline():
        words = line.decode().split()
        if words and isinstance(exchange.get(words[0]), Phone):
            exchange[words[0]].command(words[1:])
        elif words:
            print("usage: PHONE call NUMBER | PHONE answer | PHONE hangup")


async def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    parser.add_argument("--modem", action="append", default=[],
                        metavar="NUMBER=SOCKET")
    parser.add_argument("--phone", action="append", default=[],
                        metavar="NUMBER[=BEHAVIOUR]")
    args = parser.parse_args()

    exchange = {}
    for arg in args.phone:
        number, _, behaviour = arg.partition("=")
        if behaviour not in ("", "busy", "ignore", "answer", "callback"):
            parser.error(f"unknown behaviour: {behaviour}")
        exchange[number] = Phone(exchange, number, behaviour)
    for arg in args.modem:
        number, _, path = arg.partition("=")
        exchange[number] = Modem(exchange, number)
        if os.path.exists(path):
            os.unlink(path)
        await asyncio.start_unix_server(exchange[number].serve, path)
    print("exchange ready", flush=True)
    if any(isinstance(x, Phone) and not x.behaviour
           for x in exchange.values()):
        await keyboard(exchange)
    await asyncio.Event().wait()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
