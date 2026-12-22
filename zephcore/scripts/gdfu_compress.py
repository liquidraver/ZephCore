#!/usr/bin/env python3
"""Compress a firmware image for a GDFU package: a zlib stream, padded to the
multiple of 4 bytes GDFU senders ask for."""
import sys
import zlib

with open(sys.argv[1], "rb") as f:
    data = zlib.compress(f.read(), 9)
with open(sys.argv[2], "wb") as f:
    f.write(data + b"\xff" * (-len(data) % 4))
