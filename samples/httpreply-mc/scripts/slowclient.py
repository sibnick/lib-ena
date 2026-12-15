#!/usr/bin/env python3
"""Slow-reader probe for EPOLLOUT retry. [Ticket d1d7572392]

Open connections, pipeline N requests each, stop reading for a while
so the server send buffers fill and responses queue, then read the
full response set and verify the count. Queued output exercises the
EPOLLOUT registration and the readiness-driven drain.

Usage: slowclient.py HOST PORT [CONNS] [PIPE] [HOLD_SECONDS]
"""

import socket
import sys
import time

host = sys.argv[1]
port = int(sys.argv[2])
conns = int(sys.argv[3]) if len(sys.argv) > 3 else 50
pipe = int(sys.argv[4]) if len(sys.argv) > 4 else 500
hold = float(sys.argv[5]) if len(sys.argv) > 5 else 3.0

REQ = b"GET /plaintext HTTP/1.1\r\nHost: x\r\nConnection: keep-alive\r\n\r\n"
BODY = b"HTTP/1.1 200 OK"


def main():
    socks = []
    for i in range(conns):
        s = socket.create_connection((host, port), timeout=30)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        socks.append(s)

    blob = REQ * pipe
    for s in socks:
        s.sendall(blob)
    print(f"sent {pipe} pipelined requests on {conns} connections")

    time.sleep(hold)

    total = 0
    for s in socks:
        got = 0
        buf = b""
        while got < pipe:
            data = s.recv(262144)
            if not data:
                break
            buf += data
            got = buf.count(BODY)
        total += got
        if got != pipe:
            print(f"SHORT read: got {got} of {pipe}")
        s.close()
    print(f"verified {total} responses of {conns * pipe}")
    return 0 if total == conns * pipe else 1


sys.exit(main())
