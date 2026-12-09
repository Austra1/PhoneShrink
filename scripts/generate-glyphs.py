#!/usr/bin/env python3
"""
Compile Lucide 24x24 SVG icons into src/ui/appearance/glyph_data.inl.
Pure Python standard library; zero runtime Qt6Svg dependency.
"""

from __future__ import annotations

import math
import os
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import List, Tuple

ROOT = Path(__file__).resolve().parent.parent
LUCIDE_DIR = ROOT / "third_party" / "lucide-icons" / "icons"
OUTPUT_FILE = ROOT / "src" / "ui" / "appearance" / "glyph_data.inl"

# Exact order MUST match enum class Glyph in src/ui/appearance/icons.h.
# The first 12 entries preserve the legacy 0.17.0 enum values and names.
GLYPH_MAP: List[Tuple[str, str]] = [
    # Original 12 glyphs (immutable order & names)
    ("Back", "chevron-left"),
    ("Search", "search"),
    ("Queue", "layers"),
    ("More", "ellipsis"),
    ("Phone", "smartphone"),
    ("Folder", "folder"),
    ("Play", "play"),
    ("Image", "image"),
    ("Check", "check"),
    ("Warning", "triangle-alert"),
    ("Copy", "copy"),
    ("Refresh", "refresh-cw"),
    # Navigation & window
    ("ChevronRight", "chevron-right"),
    ("ChevronDown", "chevron-down"),
    ("ChevronUp", "chevron-up"),
    ("ExternalLink", "external-link"),
    ("Minimize", "minus"),
    ("Maximize", "square"),
    ("Restore", "__builtin_restore"),
    ("Close", "x"),
    # Media & files
    ("Video", "film"),
    ("FolderOpen", "folder-open"),
    ("FileVideo", "file-video"),
    ("FileImage", "file-image"),
    ("Film", "clapperboard"),
    ("Sparkles", "sparkles"),
    # Connection & device
    ("Usb", "usb"),
    ("Cable", "cable"),
    ("Unplug", "unplug"),
    ("PlugZap", "plug-zap"),
    # Playback & compare
    ("Pause", "pause"),
    ("Square", "square"),
    ("ZoomIn", "zoom-in"),
    ("Columns2", "columns-2"),
    ("Eye", "eye"),
    ("Sliders", "sliders-horizontal"),
    # Queue & actions
    ("ListChecks", "list-checks"),
    ("History", "history"),
    ("HardDrive", "hard-drive"),
    ("Trash2", "trash-2"),
    ("RotateCcw", "rotate-ccw"),
    ("Download", "download"),
    ("ArrowRightLeft", "arrow-left-right"),
    ("Plus", "plus"),
    ("Filter", "list-filter"),
    ("X", "x"),
    # Status & settings
    ("CheckCircle", "circle-check"),
    ("AlertCircle", "circle-alert"),
    ("Info", "info"),
    ("ShieldCheck", "shield-check"),
    ("Cpu", "cpu"),
    ("Settings", "settings"),
    ("Sun", "sun"),
    ("Moon", "moon"),
    ("Monitor", "monitor"),
    # Extra high-utility glyphs
    ("FileText", "file-text"),
    ("Palette", "palette"),
    ("Clock", "clock"),
]

# Built-in crisp 24x24 geometric SVG for Windows Restore (overlapping squares)
BUILTIN_SVGS = {
    "__builtin_restore": (
        '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24">'
        '<rect x="4" y="8" width="12" height="12" rx="2" />'
        '<path d="M8 8V6a2 2 0 0 1 2-2h8a2 2 0 0 1 2 2v8a2 2 0 0 1-2 2h-2" />'
        '</svg>'
    ),
}

# Op codes emitted to glyph_data.inl
OP_MOVE = 0      # x, y
OP_LINE = 1      # x, y
OP_CUBIC = 2     # c1x, c1y, c2x, c2y, x, y
OP_CLOSE = 3     # (no coords)
OP_ELLIPSE = 4   # cx, cy, rx, ry
OP_RRECT = 5     # x, y, w, h, rx, ry

NUM_RE = re.compile(r"[+-]?(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?")


class _SvgPathScanner:
    """Spec-compliant SVG path data tokenizer supporting packed arc flags."""

    def __init__(self, d: str) -> None:
        self.d = d
        self.pos = 0
        self.n = len(d)

    def _skip_sep(self) -> None:
        while self.pos < self.n and self.d[self.pos] in " \t\r\n,":
            self.pos += 1

    def eof(self) -> bool:
        self._skip_sep()
        return self.pos >= self.n

    def peek_cmd(self) -> str:
        self._skip_sep()
        if self.pos < self.n and self.d[self.pos].isalpha():
            return self.d[self.pos]
        return ""

    def read_cmd(self) -> str:
        self._skip_sep()
        ch = self.d[self.pos]
        self.pos += 1
        return ch

    def read_number(self) -> float:
        self._skip_sep()
        m = NUM_RE.match(self.d, self.pos)
        if not m:
            raise ValueError(f"Expected number at pos {self.pos} in {self.d!r}")
        self.pos = m.end()
        return float(m.group(0))

    def read_flag(self) -> int:
        self._skip_sep()
        if self.pos >= self.n or self.d[self.pos] not in ("0", "1"):
            raise ValueError(f"Expected arc flag 0/1 at pos {self.pos} in {self.d!r}")
        v = 1 if self.d[self.pos] == "1" else 0
        self.pos += 1
        return v


def _arc_to_cubics(
    x1: float, y1: float, rx: float, ry: float, phi_deg: float,
    large_arc: int, sweep: int, x2: float, y2: float
) -> List[Tuple[float, float, float, float, float, float]]:
    """W3C SVG 1.1 F.6.5/F.6.6 elliptical arc to cubic Bezier segments."""
    if abs(x1 - x2) < 1e-9 and abs(y1 - y2) < 1e-9:
        return []
    rx, ry = abs(rx), abs(ry)
    if rx < 1e-9 or ry < 1e-9:
        return [(x1, y1, x2, y2, x2, y2)]

    phi = math.radians(phi_deg % 360.0)
    cos_p, sin_p = math.cos(phi), math.sin(phi)

    dx2 = (x1 - x2) * 0.5
    dy2 = (y1 - y2) * 0.5
    x1p = cos_p * dx2 + sin_p * dy2
    y1p = -sin_p * dx2 + cos_p * dy2

    rx_sq = rx * rx
    ry_sq = ry * ry
    x1p_sq = x1p * x1p
    y1p_sq = y1p * y1p

    lam = x1p_sq / rx_sq + y1p_sq / ry_sq
    if lam > 1.0:
        s = math.sqrt(lam)
        rx *= s
        ry *= s
        rx_sq = rx * rx
        ry_sq = ry * ry

    num = max(0.0, rx_sq * ry_sq - rx_sq * y1p_sq - ry_sq * x1p_sq)
    den = rx_sq * y1p_sq + ry_sq * x1p_sq
    coef = math.sqrt(num / den) if den > 1e-12 else 0.0
    if large_arc == sweep:
        coef = -coef

    cxp = coef * (rx * y1p / ry)
    cyp = coef * (-ry * x1p / rx)

    cx = cos_p * cxp - sin_p * cyp + (x1 + x2) * 0.5
    cy = sin_p * cxp + cos_p * cyp + (y1 + y2) * 0.5

    def vec_angle(ux: float, uy: float, vx: float, vy: float) -> float:
        dot = ux * vx + uy * vy
        mag = math.hypot(ux, uy) * math.hypot(vx, vy)
        if mag < 1e-12:
            return 0.0
        val = max(-1.0, min(1.0, dot / mag))
        ang = math.acos(val)
        return -ang if (ux * vy - uy * vx) < 0 else ang

    vx1 = (x1p - cxp) / rx
    vy1 = (y1p - cyp) / ry
    vx2 = (-x1p - cxp) / rx
    vy2 = (-y1p - cyp) / ry

    theta1 = vec_angle(1.0, 0.0, vx1, vy1)
    dtheta = vec_angle(vx1, vy1, vx2, vy2)
    if not sweep and dtheta > 0:
        dtheta -= 2.0 * math.pi
    elif sweep and dtheta < 0:
        dtheta += 2.0 * math.pi

    segs = max(1, int(math.ceil(abs(dtheta) / (math.pi * 0.5))))
    delta = dtheta / segs
    alpha = (4.0 / 3.0) * math.tan(delta * 0.25)

    def map_pt(ux: float, uy: float) -> Tuple[float, float]:
        px = rx * ux
        py = ry * uy
        return (cos_p * px - sin_p * py + cx, sin_p * px + cos_p * py + cy)

    out: List[Tuple[float, float, float, float, float, float]] = []
    t = theta1
    for _ in range(segs):
        t2 = t + delta
        c1, s1 = math.cos(t), math.sin(t)
        c2, s2 = math.cos(t2), math.sin(t2)
        p1 = map_pt(c1 - alpha * s1, s1 + alpha * c1)
        p2 = map_pt(c2 + alpha * s2, s2 - alpha * c2)
        pe = map_pt(c2, s2)
        out.append((p1[0], p1[1], p2[0], p2[1], pe[0], pe[1]))
        t = t2
    return out


def parse_path_d(d: str, ops: List[int], coords: List[float]) -> None:
    sc = _SvgPathScanner(d)
    cmd = ""
    cx = cy = 0.0
    sx = sy = 0.0
    last_ctrl_x = last_ctrl_y = 0.0
    last_cmd = ""

    while not sc.eof():
        if sc.peek_cmd():
            cmd = sc.read_cmd()
        elif cmd == "":
            break

        if cmd in ("M", "m"):
            rel = cmd == "m"
            x, y = sc.read_number(), sc.read_number()
            if rel:
                x += cx
                y += cy
            cx, cy = x, y
            sx, sy = x, y
            ops.append(OP_MOVE)
            coords.extend([cx, cy])
            last_cmd = cmd
            cmd = "l" if rel else "L"
        elif cmd in ("L", "l"):
            rel = cmd == "l"
            x, y = sc.read_number(), sc.read_number()
            if rel:
                x += cx
                y += cy
            cx, cy = x, y
            ops.append(OP_LINE)
            coords.extend([cx, cy])
            last_cmd = cmd
        elif cmd in ("H", "h"):
            rel = cmd == "h"
            x = sc.read_number()
            cx = cx + x if rel else x
            ops.append(OP_LINE)
            coords.extend([cx, cy])
            last_cmd = cmd
        elif cmd in ("V", "v"):
            rel = cmd == "v"
            y = sc.read_number()
            cy = cy + y if rel else y
            ops.append(OP_LINE)
            coords.extend([cx, cy])
            last_cmd = cmd
        elif cmd in ("C", "c"):
            rel = cmd == "c"
            x1, y1, x2, y2, x, y = [sc.read_number() for _ in range(6)]
            if rel:
                x1 += cx; y1 += cy; x2 += cx; y2 += cy; x += cx; y += cy
            ops.append(OP_CUBIC)
            coords.extend([x1, y1, x2, y2, x, y])
            last_ctrl_x, last_ctrl_y = x2, y2
            cx, cy = x, y
            last_cmd = cmd
        elif cmd in ("S", "s"):
            rel = cmd == "s"
            if last_cmd in ("C", "c", "S", "s"):
                x1 = 2.0 * cx - last_ctrl_x
                y1 = 2.0 * cy - last_ctrl_y
            else:
                x1, y1 = cx, cy
            x2, y2, x, y = [sc.read_number() for _ in range(4)]
            if rel:
                x2 += cx; y2 += cy; x += cx; y += cy
            ops.append(OP_CUBIC)
            coords.extend([x1, y1, x2, y2, x, y])
            last_ctrl_x, last_ctrl_y = x2, y2
            cx, cy = x, y
            last_cmd = cmd
        elif cmd in ("Q", "q"):
            rel = cmd == "q"
            qx, qy, x, y = [sc.read_number() for _ in range(4)]
            if rel:
                qx += cx; qy += cy; x += cx; y += cy
            c1x = cx + (2.0 / 3.0) * (qx - cx)
            c1y = cy + (2.0 / 3.0) * (qy - cy)
            c2x = x + (2.0 / 3.0) * (qx - x)
            c2y = y + (2.0 / 3.0) * (qy - y)
            ops.append(OP_CUBIC)
            coords.extend([c1x, c1y, c2x, c2y, x, y])
            last_ctrl_x, last_ctrl_y = qx, qy
            cx, cy = x, y
            last_cmd = cmd
        elif cmd in ("T", "t"):
            rel = cmd == "t"
            if last_cmd in ("Q", "q", "T", "t"):
                qx = 2.0 * cx - last_ctrl_x
                qy = 2.0 * cy - last_ctrl_y
            else:
                qx, qy = cx, cy
            x, y = sc.read_number(), sc.read_number()
            if rel:
                x += cx; y += cy
            c1x = cx + (2.0 / 3.0) * (qx - cx)
            c1y = cy + (2.0 / 3.0) * (qy - cy)
            c2x = x + (2.0 / 3.0) * (qx - x)
            c2y = y + (2.0 / 3.0) * (qy - y)
            ops.append(OP_CUBIC)
            coords.extend([c1x, c1y, c2x, c2y, x, y])
            last_ctrl_x, last_ctrl_y = qx, qy
            cx, cy = x, y
            last_cmd = cmd
        elif cmd in ("A", "a"):
            rel = cmd == "a"
            rx = sc.read_number()
            ry = sc.read_number()
            rot = sc.read_number()
            large_arc = sc.read_flag()
            sweep = sc.read_flag()
            x = sc.read_number()
            y = sc.read_number()
            if rel:
                x += cx
                y += cy
            for seg in _arc_to_cubics(cx, cy, rx, ry, rot, large_arc, sweep, x, y):
                ops.append(OP_CUBIC)
                coords.extend(seg)
            cx, cy = x, y
            last_cmd = cmd
        elif cmd in ("Z", "z"):
            ops.append(OP_CLOSE)
            cx, cy = sx, sy
            last_cmd = cmd
            cmd = ""
        else:
            raise ValueError(f"Unsupported SVG path command: {cmd!r}")


def parse_points(s: str) -> List[Tuple[float, float]]:
    nums = [float(x) for x in re.findall(r"[+-]?(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?", s)]
    return [(nums[i], nums[i + 1]) for i in range(0, len(nums) - 1, 2)]


def parse_svg_text(svg_text: str) -> Tuple[List[int], List[float]]:
    root = ET.fromstring(svg_text)
    ops: List[int] = []
    coords: List[float] = []

    def strip_ns(tag: str) -> str:
        return tag.split("}", 1)[-1] if "}" in tag else tag

    for elem in root.iter():
        tag = strip_ns(elem.tag)
        if tag == "path":
            d = elem.attrib.get("d", "")
            if d:
                parse_path_d(d, ops, coords)
        elif tag == "circle":
            cx = float(elem.attrib.get("cx", "0"))
            cy = float(elem.attrib.get("cy", "0"))
            r = float(elem.attrib.get("r", "0"))
            ops.append(OP_ELLIPSE)
            coords.extend([cx, cy, r, r])
        elif tag == "ellipse":
            cx = float(elem.attrib.get("cx", "0"))
            cy = float(elem.attrib.get("cy", "0"))
            rx = float(elem.attrib.get("rx", "0"))
            ry = float(elem.attrib.get("ry", "0"))
            ops.append(OP_ELLIPSE)
            coords.extend([cx, cy, rx, ry])
        elif tag == "rect":
            x = float(elem.attrib.get("x", "0"))
            y = float(elem.attrib.get("y", "0"))
            w = float(elem.attrib.get("width", "0"))
            h = float(elem.attrib.get("height", "0"))
            rx_s = elem.attrib.get("rx")
            ry_s = elem.attrib.get("ry")
            rx = float(rx_s) if rx_s is not None else (float(ry_s) if ry_s is not None else 0.0)
            ry = float(ry_s) if ry_s is not None else rx
            ops.append(OP_RRECT)
            coords.extend([x, y, w, h, rx, ry])
        elif tag == "line":
            x1 = float(elem.attrib.get("x1", "0"))
            y1 = float(elem.attrib.get("y1", "0"))
            x2 = float(elem.attrib.get("x2", "0"))
            y2 = float(elem.attrib.get("y2", "0"))
            ops.append(OP_MOVE)
            coords.extend([x1, y1])
            ops.append(OP_LINE)
            coords.extend([x2, y2])
        elif tag in ("polyline", "polygon"):
            pts = parse_points(elem.attrib.get("points", ""))
            if pts:
                ops.append(OP_MOVE)
                coords.extend([pts[0][0], pts[0][1]])
                for px, py in pts[1:]:
                    ops.append(OP_LINE)
                    coords.extend([px, py])
                if tag == "polygon":
                    ops.append(OP_CLOSE)
    return ops, coords


def format_float(v: float) -> str:
    if abs(v) < 1e-6:
        return "0.0f"
    s = f"{v:.4f}".rstrip("0").rstrip(".")
    if "." not in s:
        s += ".0"
    return s + "f"


def main() -> int:
    all_ops: List[int] = []
    all_coords: List[float] = []
    entries: List[Tuple[str, int, int, int]] = []  # (name, op_offset, op_count, coord_offset)

    for glyph_name, src_name in GLYPH_MAP:
        if src_name in BUILTIN_SVGS:
            svg_text = BUILTIN_SVGS[src_name]
        else:
            svg_path = LUCIDE_DIR / f"{src_name}.svg"
            if not svg_path.is_file():
                print(f"ERROR: Missing SVG icon: {svg_path}", file=sys.stderr)
                return 1
            svg_text = svg_path.read_text(encoding="utf-8")

        ops, coords = parse_svg_text(svg_text)
        if not ops:
            print(f"ERROR: Empty geometry for {glyph_name} ({src_name})", file=sys.stderr)
            return 1
        entries.append((glyph_name, len(all_ops), len(ops), len(all_coords)))
        all_ops.extend(ops)
        all_coords.extend(coords)

    lines: List[str] = [
        "// AUTO-GENERATED by scripts/generate-glyphs.py from third_party/lucide-icons (ISC License).",
        "// Do not edit by hand; re-run `python scripts/generate-glyphs.py` to regenerate.",
        "#pragma once",
        "",
        "namespace phoneshrink::appearance::detail {",
        "",
        "enum GlyphOp : unsigned char {",
        "    kOpMove = 0,",
        "    kOpLine = 1,",
        "    kOpCubic = 2,",
        "    kOpClose = 3,",
        "    kOpEllipse = 4,",
        "    kOpRoundRect = 5,",
        "};",
        "",
        "struct GlyphEntry {",
        "    unsigned short opOffset;",
        "    unsigned short opCount;",
        "    unsigned short coordOffset;",
        "};",
        "",
        f"inline constexpr int kGlyphCount = {len(entries)};",
        "",
        "inline constexpr unsigned char kGlyphOps[] = {",
    ]
    for i in range(0, len(all_ops), 24):
        chunk = ", ".join(str(x) for x in all_ops[i : i + 24])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("")
    lines.append("inline constexpr float kGlyphCoords[] = {")
    for i in range(0, len(all_coords), 12):
        chunk = ", ".join(format_float(x) for x in all_coords[i : i + 12])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("")
    lines.append("inline constexpr GlyphEntry kGlyphTable[] = {")
    for name, op_off, op_cnt, c_off in entries:
        lines.append(f"    {{{op_off}, {op_cnt}, {c_off}}}, // {name}")
    lines.append("};")
    lines.append("")
    lines.append("} // namespace phoneshrink::appearance::detail")
    lines.append("")

    OUTPUT_FILE.parent.mkdir(parents=True, exist_ok=True)
    OUTPUT_FILE.write_text("\n".join(lines), encoding="utf-8")
    print(f"Generated {OUTPUT_FILE} ({len(entries)} glyphs, {len(all_ops)} ops, {len(all_coords)} floats)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
