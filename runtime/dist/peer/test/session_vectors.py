"""Independent stdlib vectors for session.c's HKDF/proof/READY contract.

Fixed public test keys/nonces only. This is not a random identity generator.
Run directly to reproduce the constants embedded in test_session.c.
"""
import hashlib
import hmac
import json
import struct


def hello(peer, boot, nonce, role):
    return (struct.pack("<I4sHBBQQI", 108, b"GGP2", 2, role, 2, 7, 1, 4096)
            + bytes([9])*16 + bytes([peer])*16 + bytes([boot])*16 + bytes([nonce])*32)


a, b = hello(1, 11, 21, 1), hello(2, 12, 22, 2)
transcript = a + b
session = hashlib.sha256(b"gogo-peer-v2-session" + transcript).digest()[:16]
salt = hashlib.sha256(b"gogo-peer-v2-handshake-keys" + transcript).digest()
prk = hmac.digest(salt, bytes([0x42])*32, "sha256")
auth = hmac.digest(prk, b"gogo-peer-v2-auth-key" + salt + b"\x01", "sha256")
frame_key = hmac.digest(prk, b"gogo-peer-v2-frame-key" + salt + b"\x01", "sha256")
out = {"dialer_hello": a.hex(), "acceptor_hello": b.hex(), "session": session.hex()}
for role in (1, 2):
    proof = struct.pack("<I4sB3x", 56, b"GGA2", role) + session
    proof += hmac.digest(auth, b"gogo-peer-v2-auth" + proof, "sha256")
    ready = struct.pack("<IB3xIQIQQ", 68, 16, 0, 0, 0, 0, 1) + session
    ready += hmac.digest(frame_key, b"gogo-peer-v2-frame" + session + bytes([role]) + ready, "sha256")[:16]
    out[f"auth_{role}"] = proof.hex()
    out[f"ready_{role}"] = ready.hex()
print(json.dumps(out, indent=2))
