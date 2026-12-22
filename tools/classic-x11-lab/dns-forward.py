#!/usr/bin/env python3
"""Forward one QEMU guest TCP DNS connection to the selected host resolver."""
import ipaddress
import os
import socket
import sys

upstream = str(ipaddress.IPv4Address(os.environ["AXON_LAB_DNS_UPSTREAM"]))


def exact(stream, count):
    data = bytearray()
    while len(data) < count:
        part = stream.read(count - len(data))
        if not part:
            return None
        data.extend(part)
    return bytes(data)


try:
    while True:
        header = exact(sys.stdin.buffer, 2)
        if header is None:
            break
        size = int.from_bytes(header, "big")
        if size < 12:
            raise ValueError("invalid DNS packet")
        query = exact(sys.stdin.buffer, size)
        if query is None:
            break
        with socket.create_connection((upstream, 53), timeout=10) as conn:
            conn.sendall(header + query)
            with conn.makefile("rb") as remote:
                reply_header = exact(remote, 2)
                if reply_header is None:
                    break
                reply = exact(remote, int.from_bytes(reply_header, "big"))
                if reply is None:
                    break
        sys.stdout.buffer.write(reply_header + reply)
        sys.stdout.buffer.flush()
except (OSError, ValueError):
    sys.exit(1)
