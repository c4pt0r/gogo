"""Independent Python stdlib wire vectors and reproducible libFuzzer seeds.

Usage: python3 runtime/dist/peer/test/vectors.py [CORPUS_DIRECTORY]
The C known-answer tests embed the printed hello/session/frame values.
This is test code; it neither authenticates a peer nor establishes a session.
"""
import hashlib
import hmac
import json
from pathlib import Path
import struct
import sys


def hello(role, peer, boot, nonce, limit, caps=3, required=1):
    return (
        struct.pack("<I4sHBBQQI", 108, b"GGP2", 2, role, 2, caps, required, limit)
        + bytes([0x77]) * 16 + bytes([peer]) * 16
        + bytes([boot]) * 16 + bytes([nonce]) * 32
    )


def tag(key, session, frame):
    return hmac.new(key, b"gogo-peer-v2-frame" + session + b"\x01" + frame,
                    hashlib.sha256).digest()[:16]


a = hello(1, 0x11, 0x33, 0x55, 4096)
b = hello(2, 0x22, 0x44, 0x66, 2048)
session = hashlib.sha256(b"gogo-peer-v2-session" + a + b).digest()[:16]
frame = struct.pack("<IBBHIQIQQ", 54, 1, 0, 0, 0x01020304,
                    0x1122334455667788, 0x05060708, 0x0102030405060708, 1) + b"\x02\x01"
frame += tag(b"peer-test-key", session, frame)
# Wide identity profile (bit 11) must be required together with Ref64 (bit 2).
WIDE = 1 | 4 | 2048
wa = hello(1, 0x11, 0x33, 0x55, 4096, WIDE, WIDE)
wb = hello(2, 0x22, 0x44, 0x66, 2048, WIDE | 2, WIDE)
wide_session = hashlib.sha256(b"gogo-peer-v2-session" + wa + wb).digest()[:16]
print(json.dumps({"hello": a.hex(), "session": session.hex(), "frame": frame.hex(),
                  "wide_hello": wa.hex(), "wide_session": wide_session.hex()}))
if len(sys.argv) > 1:
    directory = Path(sys.argv[1])
    directory.mkdir(parents=True, exist_ok=True)
    if len(sys.argv) > 2 and sys.argv[2] in ("values", "wide-values"):
        identity = bytes([1]) * 16 + bytes([33]) * 16 + struct.pack("<IQQ", 1, 2, 7)
        (directory / "pid").write_bytes(b"\x0b" + identity)
        (directory / "ref").write_bytes(b"\x0d" + identity)
        (directory / "nested").write_bytes(b"\x08\x03\x0b" + identity + b"\x0d" + identity + b"\x05\x04peer")
        (directory / "int64").write_bytes(b"\x04" + bytes([255]) * 9 + b"\x01")
        (directory / "float").write_bytes(b"\x14" + struct.pack("<d", 1.25))
        (directory / "empty").write_bytes(b"\x08\x00")
        if sys.argv[2] == "wide-values":
            ref64 = identity[:44] + struct.pack("<Q", 2**64-1)
            (directory / "ref64").write_bytes(b"\x0d" + ref64)
            (directory / "duplicate").write_bytes(b"\x08\x02\x0b" + identity + b"\x0b" + identity)
            (directory / "self-pid").write_bytes(b"\x0b" + bytes([2])*16 + bytes([34])*16 + struct.pack("<IQQ", 2, 3, 65538))
            (directory / "malformed-after-pid").write_bytes(b"\x08\x02\x0b" + identity + b"\xff")
            (directory / "oom-after-pid").write_bytes(b"\x0b" + identity[:-1] + b"\xbe")
            (directory / "quota-after-ref").write_bytes(b"\x0d" + ref64[:-1] + b"\xef")
        sys.exit(0)
    (directory / "hello").write_bytes(a)
    (directory / "wide-hello").write_bytes(wa)
    (directory / "identity").write_bytes(bytes([1]) * 16 + bytes([33]) * 16
                                          + struct.pack("<IQQ", 0, 1, 2))
    plain = struct.pack("<IBBHIQIQQ", 38, 1, 0, 0, 0, 1, 1, 2, 1) + b"\x02\x01"
    (directory / "send-tls").write_bytes(plain)
    authenticated = struct.pack("<I", 54) + plain[4:]
    authenticated += tag(b"fuzz", b"\x01" + bytes(15), authenticated)
    (directory / "send-hmac").write_bytes(authenticated)
