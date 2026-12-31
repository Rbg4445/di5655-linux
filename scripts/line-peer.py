#!/usr/bin/env python3
"""The other end of the phone line for run-test.sh: calls the virtual card."""
import hashlib
import socket
import sys
import time


def call():
    """Connect to the card's line, i.e. make its phone ring."""
    for _ in range(100):
        try:
            s = socket.socket(socket.AF_UNIX)
            s.connect(sys.argv[1])
            s.settimeout(40)
            return s
        except OSError:
            time.sleep(0.1)
    sys.exit("cannot reach QEMU")


def wait_hangup(s, what):
    while s.recv(4096):
        pass
    print(what, "ended by the card")


s = call()
f = s.makefile("rb")
assert f.readline() == b"hello from guest\n"
data = bytes(i * 7 % 251 for i in range(40000))
s.sendall(b"hello from host\n" + data)
assert hashlib.md5(data).hexdigest().encode() in f.readline()
print("call 1: data identical")
f.close()
s.close()

time.sleep(1)
wait_hangup(call(), "call 2 (ATH)")
time.sleep(1)
wait_hangup(call(), "call 3 (DTR)")
