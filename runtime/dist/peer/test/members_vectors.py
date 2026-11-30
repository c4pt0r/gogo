"""Independent stdlib membership digest vectors and optional fuzz corpus.

Public deterministic fixture records only, no authentication credentials.
Run with --corpus DIR to seed both raw parsers and length-prefixed sequences.
"""
import argparse
import hashlib
import json
import struct
from pathlib import Path


def record(peer, boot=2):
    data = bytearray(512)
    data[:2] = peer.to_bytes(2, "big")
    data[16:18] = boot.to_bytes(2, "big")
    struct.pack_into("<QQ", data, 32, 1, 5)
    data[49:52] = bytes([1, 1, 4])
    data[52:56] = b"node"
    data[84:88] = bytes([127, 0, 0, 1])
    struct.pack_into("<H", data, 88, 9000)
    struct.pack_into("<IH", data, 116, 1000, 1)
    struct.pack_into("<IQ", data, 128, 0, 7)
    return bytes(data)


def digest(records):
    sha = hashlib.sha256(b"gogo-peer-members-v1")
    for item in records:
        data = bytearray(item)
        data[116:120] = bytes(4)
        sha.update(data)
    return sha.digest()


def packet(kind, epoch, records, first=0, full=None):
    full = records if full is None else full
    data = bytearray(64)
    data[:4] = b"GGM1"
    data[4:6] = bytes([kind, 1])
    struct.pack_into("<HQHH", data, 6, len(records), epoch, first, len(full))
    data[32:64] = digest(full)
    return bytes(data) + b"".join(records)


def corpus(directory):
    directory.mkdir(parents=True, exist_ok=True)
    (directory / "record").write_bytes(record(1))
    for count in [0, 1, 3, 7, 10, 14]:
        records = [record(i + 1) for i in range(count)]
        summary = packet(1, 1, [], full=records)
        (directory / f"summary-{count}").write_bytes(summary)
        pages = [packet(3, 1, records[i:i+7], i, records)
                 for i in range(0, count, 7)] or [packet(3, 1, [])]
        for i, page in enumerate(pages):
            (directory / f"page-{count}-{i}").write_bytes(page)
        sequence = b"".join(struct.pack("<H", len(p)) + p for p in [summary] + pages)
        (directory / f"sequence-{count}").write_bytes(sequence)
    for kind, count in [(4, 7), (5, 1)]:
        data = packet(kind, 1, [record(i + 1) for i in range(count)])
        (directory / f"packet-{kind}").write_bytes(data)
        (directory / f"wrapped-{kind}").write_bytes(struct.pack("<H", len(data)) + data)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--corpus", type=Path)
    args = parser.parse_args()
    print(json.dumps({"record_digest": digest([record(1)]).hex(),
                      "empty_digest": digest([]).hex()}, indent=2))
    if args.corpus:
        corpus(args.corpus)
