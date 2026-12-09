"""Modify the final sample of a generated, non-fragmented H.264 MP4 for marker tests."""
import json
import struct
import sys
from pathlib import Path

folder = Path(sys.argv[1])
video = bytearray((folder / "clean.mp4").read_bytes())
packets = json.loads((folder / "clean-packets.json").read_text(encoding="utf8"))["packets"]
sizes = b"".join(struct.pack(">I", int(p["size"])) for p in packets)
start = video.find(sizes)
assert len(packets) == 90 and start >= 16 and video[start - 16:start - 12] == b"stsz"
assert video.find(sizes, start + 1) < 0
middle = next(i for i in range(30, 60)
              if int(packets[i]["pos"]) + int(packets[i]["size"]) < int(packets[i + 1]["pos"]))
for name, header, index in (("sequence-end", 0x0a, 89), ("mid-marker", 0x0a, middle),
                            ("stream-end", 0x0b, 89), ("broken-slice", 0x65, 89)):
    pos, size = (int(packets[index][k]) for k in ("pos", "size"))
    assert size > 5 and pos + size <= len(video)
    buf = bytearray(video)
    struct.pack_into(">I", buf, start + 4 * index, 5)
    buf[pos:pos + 5] = b"\x00\x00\x00\x01" + bytes([header])
    (folder / (name + ".mp4")).write_bytes(buf)
