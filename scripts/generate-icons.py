"""Render PhoneShrink SVG brand icons to matched Windows ICO and Qt PNGs (stdlib only).

Supports gradients (linearGradient, radialGradient), clipPath, feDropShadow filters,
premultiplied Porter-Duff compositing, and analytical SDF anti-aliasing for <rect>,
<circle>, <line>, <polyline>, <polygon>, and <path> elements.
"""
import math
from pathlib import Path
import re
import struct
import xml.etree.ElementTree as ET
import zlib

ICON_DIR = Path(__file__).resolve().parent.parent / "src" / "ui" / "appearance" / "app-icon"
SIZES = (16, 24, 32, 48, 64, 128, 256)

_PATH_TOKEN_RE = re.compile(r"[MmLlHhVvQqCcZz]|[-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?")


def _local_tag(elem):
    return elem.tag.rsplit("}", 1)[-1]


def _parse_color(value):
    s = value.strip()
    if s.startswith("#"):
        h = s[1:]
        if len(h) == 3:
            h = "".join(c * 2 for c in h)
        if len(h) == 6:
            return (int(h[0:2], 16) / 255.0, int(h[2:4], 16) / 255.0, int(h[4:6], 16) / 255.0)
    raise ValueError(f"Unsupported color: {value}")


def _parse_num(value, ref=1.0):
    s = value.strip()
    if s.endswith("%"):
        return float(s[:-1]) / 100.0 * ref
    return float(s)


def _clamp01(v):
    return 0.0 if v <= 0.0 else (1.0 if v >= 1.0 else v)


def _parse_gradient(elem):
    tag = _local_tag(elem)
    a = elem.attrib
    units = a.get("gradientUnits", "objectBoundingBox")
    stops = []
    for child in elem:
        if _local_tag(child) == "stop":
            ca = child.attrib
            offset = _parse_num(ca.get("offset", "0"), 1.0)
            r, g, b = _parse_color(ca.get("stop-color", "#000000"))
            op = float(ca.get("stop-opacity", "1"))
            stops.append((offset, r, g, b, op))
    stops.sort(key=lambda s: s[0])
    if not stops:
        stops = [(0.0, 0.0, 0.0, 0.0, 1.0)]

    if tag == "linearGradient":
        x1 = _parse_num(a.get("x1", "0%"), 1.0 if units == "objectBoundingBox" else 64.0)
        y1 = _parse_num(a.get("y1", "0%"), 1.0 if units == "objectBoundingBox" else 64.0)
        x2 = _parse_num(a.get("x2", "100%"), 1.0 if units == "objectBoundingBox" else 64.0)
        y2 = _parse_num(a.get("y2", "0%"), 1.0 if units == "objectBoundingBox" else 64.0)
        return {"kind": "linear", "units": units, "x1": x1, "y1": y1, "x2": x2, "y2": y2, "stops": stops}

    cx = _parse_num(a.get("cx", "50%"), 1.0 if units == "objectBoundingBox" else 64.0)
    cy = _parse_num(a.get("cy", "50%"), 1.0 if units == "objectBoundingBox" else 64.0)
    r = _parse_num(a.get("r", "50%"), 1.0 if units == "objectBoundingBox" else 64.0)
    fx = _parse_num(a.get("fx", a.get("cx", "50%")), 1.0 if units == "objectBoundingBox" else 64.0)
    fy = _parse_num(a.get("fy", a.get("cy", "50%")), 1.0 if units == "objectBoundingBox" else 64.0)
    return {"kind": "radial", "units": units, "cx": cx, "cy": cy, "r": r, "fx": fx, "fy": fy, "stops": stops}


def _sample_stops(stops, t):
    if t <= stops[0][0]:
        _, r, g, b, a = stops[0]
        return r, g, b, a
    if t >= stops[-1][0]:
        _, r, g, b, a = stops[-1]
        return r, g, b, a
    for i in range(len(stops) - 1):
        t0, r0, g0, b0, a0 = stops[i]
        t1, r1, g1, b1, a1 = stops[i + 1]
        if t <= t1:
            span = t1 - t0
            u = (t - t0) / span if span > 1e-9 else 0.0
            return (
                r0 + (r1 - r0) * u,
                g0 + (g1 - g0) * u,
                b0 + (b1 - b0) * u,
                a0 + (a1 - a0) * u,
            )
    _, r, g, b, a = stops[-1]
    return r, g, b, a


def _make_paint_fn(paint_str, base_opacity, defs, bbox):
    if not paint_str or paint_str == "none":
        return None
    paint_str = paint_str.strip()
    if paint_str.startswith("url(#") and paint_str.endswith(")"):
        ref = paint_str[5:-1]
        grad = defs["gradients"][ref]
        stops = grad["stops"]
        bx0, by0, bx1, by1 = bbox
        bw = max(bx1 - bx0, 1e-6)
        bh = max(by1 - by0, 1e-6)
        if grad["kind"] == "linear":
            if grad["units"] == "objectBoundingBox":
                x1 = bx0 + grad["x1"] * bw
                y1 = by0 + grad["y1"] * bh
                x2 = bx0 + grad["x2"] * bw
                y2 = by0 + grad["y2"] * bh
            else:
                x1, y1, x2, y2 = grad["x1"], grad["y1"], grad["x2"], grad["y2"]
            dx, dy = x2 - x1, y2 - y1
            denom = dx * dx + dy * dy
            if denom < 1e-9:
                r, g, b, a = _sample_stops(stops, 0.0)
                fa = a * base_opacity
                return lambda px, py: (r, g, b, fa)

            def sample_linear(px, py):
                t = ((px - x1) * dx + (py - y1) * dy) / denom
                r, g, b, a = _sample_stops(stops, _clamp01(t))
                return r, g, b, a * base_opacity

            return sample_linear

        # Radial gradient
        if grad["units"] == "objectBoundingBox":
            cx = bx0 + grad["cx"] * bw
            cy = by0 + grad["cy"] * bh
            rad = grad["r"] * max(bw, bh)
        else:
            cx, cy, rad = grad["cx"], grad["cy"], grad["r"]
        inv_r = 1.0 / max(rad, 1e-6)

        def sample_radial(px, py):
            t = math.hypot(px - cx, py - cy) * inv_r
            r, g, b, a = _sample_stops(stops, _clamp01(t))
            return r, g, b, a * base_opacity

        return sample_radial

    r, g, b = _parse_color(paint_str)
    return lambda px, py: (r, g, b, base_opacity)


def _flatten_path(d_str):
    """Parse SVG path data into list of (points, closed) subpaths."""
    tokens = _PATH_TOKEN_RE.findall(d_str)
    idx = 0
    subpaths = []
    pts = []
    cx = cy = 0.0
    sx = sy = 0.0
    cmd = None

    def next_f():
        nonlocal idx
        v = float(tokens[idx])
        idx += 1
        return v

    while idx < len(tokens):
        tok = tokens[idx]
        if tok.isalpha():
            cmd = tok
            idx += 1
        elif cmd is None:
            raise ValueError(f"Unexpected path token: {tok}")

        if cmd in ("M", "m"):
            if pts:
                subpaths.append((pts, False))
                pts = []
            x, y = next_f(), next_f()
            if cmd == "m":
                x += cx
                y += cy
            cx = sx = x
            cy = sy = y
            pts.append((cx, cy))
            cmd = "L" if cmd == "M" else "l"
        elif cmd in ("L", "l"):
            x, y = next_f(), next_f()
            if cmd == "l":
                x += cx
                y += cy
            cx, cy = x, y
            pts.append((cx, cy))
        elif cmd in ("H", "h"):
            x = next_f()
            cx = x + cx if cmd == "h" else x
            pts.append((cx, cy))
        elif cmd in ("V", "v"):
            y = next_f()
            cy = y + cy if cmd == "v" else y
            pts.append((cx, cy))
        elif cmd in ("Q", "q"):
            qx, qy, x, y = next_f(), next_f(), next_f(), next_f()
            if cmd == "q":
                qx += cx
                qy += cy
                x += cx
                y += cy
            x0, y0 = cx, cy
            steps = 28
            for k in range(1, steps + 1):
                t = k / steps
                mt = 1.0 - t
                px = mt * mt * x0 + 2.0 * mt * t * qx + t * t * x
                py = mt * mt * y0 + 2.0 * mt * t * qy + t * t * y
                pts.append((px, py))
            cx, cy = x, y
        elif cmd in ("C", "c"):
            x1, y1, x2, y2, x, y = next_f(), next_f(), next_f(), next_f(), next_f(), next_f()
            if cmd == "c":
                x1 += cx
                y1 += cy
                x2 += cx
                y2 += cy
                x += cx
                y += cy
            x0, y0 = cx, cy
            steps = 32
            for k in range(1, steps + 1):
                t = k / steps
                mt = 1.0 - t
                px = (mt ** 3) * x0 + 3 * (mt ** 2) * t * x1 + 3 * mt * (t ** 2) * x2 + (t ** 3) * x
                py = (mt ** 3) * y0 + 3 * (mt ** 2) * t * y1 + 3 * mt * (t ** 2) * y2 + (t ** 3) * y
                pts.append((px, py))
            cx, cy = x, y
        elif cmd in ("Z", "z"):
            if pts:
                if math.hypot(pts[-1][0] - sx, pts[-1][1] - sy) > 1e-6:
                    pts.append((sx, sy))
                subpaths.append((pts, True))
                pts = []
            cx, cy = sx, sy
            cmd = None
        else:
            raise ValueError(f"Unsupported SVG path command: {cmd}")

    if pts:
        subpaths.append((pts, False))
    return subpaths


def _make_geometry(elem):
    """Return (sdf_fill_fn_or_None, dist_stroke_fn, bbox) for an SVG geometry element."""
    tag = _local_tag(elem)
    a = elem.attrib

    if tag == "rect":
        x = float(a.get("x", "0"))
        y = float(a.get("y", "0"))
        w = float(a["width"])
        h = float(a["height"])
        rx = float(a.get("rx", a.get("ry", "0")))
        r = min(rx, w * 0.5, h * 0.5)
        cx, cy = x + w * 0.5, y + h * 0.5
        hx, hy = w * 0.5 - r, h * 0.5 - r

        def rect_sdf(px, py):
            qx = abs(px - cx) - hx
            qy = abs(py - cy) - hy
            ox = qx if qx > 0.0 else 0.0
            oy = qy if qy > 0.0 else 0.0
            inside = qx if qx > qy else qy
            if inside > 0.0:
                inside = 0.0
            return math.hypot(ox, oy) + inside - r

        return rect_sdf, lambda px, py: abs(rect_sdf(px, py)), (x, y, x + w, y + h)

    if tag == "circle":
        cx = float(a.get("cx", "0"))
        cy = float(a.get("cy", "0"))
        r = float(a["r"])

        def circle_sdf(px, py):
            return math.hypot(px - cx, py - cy) - r

        return circle_sdf, lambda px, py: abs(circle_sdf(px, py)), (cx - r, cy - r, cx + r, cy + r)

    if tag == "line":
        x1, y1 = float(a["x1"]), float(a["y1"])
        x2, y2 = float(a["x2"]), float(a["y2"])
        subpaths = [([(x1, y1), (x2, y2)], False)]
    elif tag == "polyline":
        pts = [tuple(map(float, p.split(","))) for p in a["points"].split()]
        subpaths = [(pts, False)]
    elif tag == "polygon":
        pts = [tuple(map(float, p.split(","))) for p in a["points"].split()]
        if pts and pts[0] != pts[-1]:
            pts.append(pts[0])
        subpaths = [(pts, True)]
    elif tag == "path":
        subpaths = _flatten_path(a["d"])
    else:
        raise ValueError(f"Unsupported SVG element: {tag}")

    # Precompute segments and bounding box
    segs = []
    closed_loops = []
    min_x = min_y = 1e9
    max_x = max_y = -1e9
    for pts, closed in subpaths:
        for px, py in pts:
            if px < min_x:
                min_x = px
            if px > max_x:
                max_x = px
            if py < min_y:
                min_y = py
            if py > max_y:
                max_y = py
        loop_edges = []
        for (x0, y0), (x1, y1) in zip(pts, pts[1:]):
            dx, dy = x1 - x0, y1 - y0
            len2 = dx * dx + dy * dy
            if len2 > 1e-12:
                segs.append((x0, y0, dx, dy, len2))
                loop_edges.append((x0, y0, x1, y1))
        if closed and loop_edges:
            closed_loops.append(loop_edges)

    def dist_to_segs(px, py):
        best2 = 1e18
        for x0, y0, dx, dy, len2 in segs:
            t = ((px - x0) * dx + (py - y0) * dy) / len2
            if t < 0.0:
                t = 0.0
            elif t > 1.0:
                t = 1.0
            ex = px - (x0 + t * dx)
            ey = py - (y0 + t * dy)
            d2 = ex * ex + ey * ey
            if d2 < best2:
                best2 = d2
        return math.sqrt(best2)

    if closed_loops:
        def poly_sdf(px, py):
            d = dist_to_segs(px, py)
            inside = False
            for edges in closed_loops:
                for x0, y0, x1, y1 in edges:
                    if (y0 > py) != (y1 > py) and px < (x1 - x0) * (py - y0) / (y1 - y0) + x0:
                        inside = not inside
            return -d if inside else d

        return poly_sdf, dist_to_segs, (min_x, min_y, max_x, max_y)

    return None, dist_to_segs, (min_x, min_y, max_x, max_y)


def _gaussian_blur(buf, size, sigma):
    if sigma <= 0.05:
        return buf[:]
    radius = max(1, int(math.ceil(sigma * 3.0)))
    kernel = [math.exp(-0.5 * (k / sigma) ** 2) for k in range(-radius, radius + 1)]
    ksum = sum(kernel)
    kernel = [k / ksum for k in kernel]

    # Horizontal pass
    tmp = [0.0] * (size * size)
    for y in range(size):
        row = y * size
        for x in range(size):
            acc = 0.0
            for k in range(-radius, radius + 1):
                sx = x + k
                if 0 <= sx < size:
                    acc += buf[row + sx] * kernel[k + radius]
            tmp[row + x] = acc

    # Vertical pass
    out = [0.0] * (size * size)
    for y in range(size):
        row = y * size
        for x in range(size):
            acc = 0.0
            for k in range(-radius, radius + 1):
                sy = y + k
                if 0 <= sy < size:
                    acc += tmp[sy * size + x] * kernel[k + radius]
            out[row + x] = acc
    return out


def _rasterize_mask(sdf_fn, size, vb_size, bbox, pad_vb, offset_x=0.0, offset_y=0.0):
    """Evaluate smooth analytical SDF anti-aliased coverage mask over size x size."""
    px_vb = vb_size / size
    inv_px = 1.0 / px_vb
    buf = [0.0] * (size * size)

    x0 = max(0, int(math.floor((bbox[0] + offset_x - pad_vb - px_vb) / px_vb)))
    x1 = min(size, int(math.ceil((bbox[2] + offset_x + pad_vb + px_vb) / px_vb)) + 1)
    y0 = max(0, int(math.floor((bbox[1] + offset_y - pad_vb - px_vb) / px_vb)))
    y1 = min(size, int(math.ceil((bbox[3] + offset_y + pad_vb + px_vb) / px_vb)) + 1)

    for iy in range(y0, y1):
        py = (iy + 0.5) * px_vb - offset_y
        row = iy * size
        for ix in range(x0, x1):
            px = (ix + 0.5) * px_vb - offset_x
            d = sdf_fn(px, py)
            cov = 0.5 - d * inv_px
            if cov > 0.0:
                buf[row + ix] = 1.0 if cov >= 1.0 else cov
    return buf


def _parse_defs(root):
    defs = {"gradients": {}, "clips": {}, "filters": {}}
    for elem in root:
        if _local_tag(elem) != "defs":
            continue
        for child in elem:
            tag = _local_tag(child)
            cid = child.attrib.get("id")
            if not cid:
                continue
            if tag in ("linearGradient", "radialGradient"):
                defs["gradients"][cid] = _parse_gradient(child)
            elif tag == "clipPath":
                geoms = [_make_geometry(g) for g in child]
                defs["clips"][cid] = geoms
            elif tag == "filter":
                shadows = []
                for fe in child:
                    if _local_tag(fe) == "feDropShadow":
                        fa = fe.attrib
                        r, g, b = _parse_color(fa.get("flood-color", "#000000"))
                        shadows.append({
                            "dx": float(fa.get("dx", "0")),
                            "dy": float(fa.get("dy", "0")),
                            "std": float(fa.get("stdDeviation", "0")),
                            "color": (r, g, b),
                            "opacity": float(fa.get("flood-opacity", "1")),
                        })
                defs["filters"][cid] = shadows
    return defs


def _composite_over(canvas, size, mask, paint_fn, vb_size, clip_mask=None):
    px_vb = vb_size / size
    for iy in range(size):
        py = (iy + 0.5) * px_vb
        row = iy * size
        for ix in range(size):
            m = mask[row + ix]
            if m <= 1e-6:
                continue
            if clip_mask is not None:
                m *= clip_mask[row + ix]
                if m <= 1e-6:
                    continue
            px = (ix + 0.5) * px_vb
            sr, sg, sb, sa = paint_fn(px, py)
            a = sa * m
            if a <= 1e-6:
                continue
            idx = (row + ix) * 4
            inv = 1.0 - a
            canvas[idx] = sr * a + canvas[idx] * inv
            canvas[idx + 1] = sg * a + canvas[idx + 1] * inv
            canvas[idx + 2] = sb * a + canvas[idx + 2] * inv
            canvas[idx + 3] = a + canvas[idx + 3] * inv


def render(size, svg_path):
    root = ET.parse(svg_path).getroot()
    vb = [float(v) for v in root.attrib.get("viewBox", "0 0 64 64").split()]
    vb_size = vb[2]
    defs = _parse_defs(root)

    # Pre-rasterize clip masks on demand
    clip_cache = {}

    def get_clip(clip_attr):
        if not clip_attr or not clip_attr.startswith("url(#"):
            return None
        cid = clip_attr[5:-1]
        if cid not in clip_cache:
            combined = [0.0] * (size * size)
            for fill_sdf, _, bbox in defs["clips"][cid]:
                if fill_sdf is not None:
                    m = _rasterize_mask(fill_sdf, size, vb_size, bbox, 0.0)
                    for i in range(size * size):
                        if m[i] > combined[i]:
                            combined[i] = m[i]
            clip_cache[cid] = combined
        return clip_cache[cid]

    canvas = [0.0] * (size * size * 4)

    def render_node(elem, inherited_opacity=1.0, inherited_clip=None):
        tag = _local_tag(elem)
        if tag == "defs":
            return
        a = elem.attrib
        elem_op = inherited_opacity * float(a.get("opacity", "1"))
        clip_mask = get_clip(a.get("clip-path")) or inherited_clip

        if tag == "g":
            for child in elem:
                render_node(child, elem_op, clip_mask)
            return

        fill_sdf, stroke_dist, bbox = _make_geometry(elem)
        fill_attr = a.get("fill", "#000000")
        fill_op = elem_op * float(a.get("fill-opacity", "1"))
        fill_paint = _make_paint_fn(fill_attr, fill_op, defs, bbox) if fill_sdf is not None else None

        stroke_attr = a.get("stroke", "none")
        stroke_w = float(a.get("stroke-width", "1"))
        stroke_op = elem_op * float(a.get("stroke-opacity", "1"))
        stroke_paint = _make_paint_fn(stroke_attr, stroke_op, defs, bbox)

        half_sw = stroke_w * 0.5
        stroke_sdf = (lambda px, py: stroke_dist(px, py) - half_sw) if stroke_paint is not None else None

        # Render any drop-shadow filters behind the shape
        filter_attr = a.get("filter")
        if filter_attr and filter_attr.startswith("url(#") and filter_attr.endswith(")"):
            fid = filter_attr[5:-1]
            for sh in defs["filters"].get(fid, ()):
                shadow_mask = [0.0] * (size * size)
                if fill_paint is not None:
                    fm = _rasterize_mask(fill_sdf, size, vb_size, bbox, 0.0, sh["dx"], sh["dy"])
                    for i in range(size * size):
                        if fm[i] > shadow_mask[i]:
                            shadow_mask[i] = fm[i]
                if stroke_sdf is not None:
                    sm = _rasterize_mask(stroke_sdf, size, vb_size, bbox, half_sw, sh["dx"], sh["dy"])
                    for i in range(size * size):
                        if sm[i] > shadow_mask[i]:
                            shadow_mask[i] = sm[i]
                sigma_px = sh["std"] * (size / vb_size)
                blurred = _gaussian_blur(shadow_mask, size, sigma_px)
                fr, fg, fb = sh["color"]
                fop = sh["opacity"] * elem_op
                _composite_over(canvas, size, blurred, lambda px, py, c=(fr, fg, fb, fop): c, vb_size, clip_mask)

        if fill_paint is not None:
            fill_mask = _rasterize_mask(fill_sdf, size, vb_size, bbox, 0.0)
            _composite_over(canvas, size, fill_mask, fill_paint, vb_size, clip_mask)

        if stroke_sdf is not None:
            stroke_mask = _rasterize_mask(stroke_sdf, size, vb_size, bbox, half_sw)
            _composite_over(canvas, size, stroke_mask, stroke_paint, vb_size, clip_mask)

    for child in root:
        render_node(child)

    pixels = bytearray(size * size * 4)
    for i in range(size * size):
        idx = i * 4
        a = canvas[idx + 3]
        if a > 1e-6:
            inv_a = 1.0 / a
            pixels[idx] = round(_clamp01(canvas[idx] * inv_a) * 255.0)
            pixels[idx + 1] = round(_clamp01(canvas[idx + 1] * inv_a) * 255.0)
            pixels[idx + 2] = round(_clamp01(canvas[idx + 2] * inv_a) * 255.0)
            pixels[idx + 3] = round(_clamp01(a) * 255.0)
    return pixels


def png(size, pixels):
    def chunk(tag, data):
        return (
            struct.pack(">I", len(data))
            + tag
            + data
            + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
        )

    rows = b"".join(b"\0" + pixels[i:i + 4 * size] for i in range(0, len(pixels), 4 * size))
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(rows, 9))
        + chunk(b"IEND", b"")
    )


def dib(size, pixels):
    xor, mask = bytearray(), bytearray()
    for y in reversed(range(size)):
        rowmask = bytearray(math.ceil(size / 32) * 4)
        for x in range(size):
            i = 4 * (y * size + x)
            r, g, b, a = pixels[i:i + 4]
            xor.extend((b, g, r, a))
            if not a:
                rowmask[x // 8] |= 0x80 >> (x % 8)
        mask.extend(rowmask)
    return struct.pack("<IiiHHIIiiII", 40, size, size * 2, 1, 32, 0, 0, 0, 0, 0, 0) + xor + mask


def main():
    entries, images = bytearray(), bytearray()
    for size in SIZES:
        svg = ICON_DIR / ("app-small.svg" if size <= 32 else "app.svg")
        pixels = render(size, svg)
        frame = png(size, pixels)
        (ICON_DIR / f"{size}.png").write_bytes(frame)
        image = frame if size == 256 else dib(size, pixels)
        entries.extend(
            struct.pack(
                "<BBBBHHII",
                size % 256,
                size % 256,
                0,
                0,
                1,
                32,
                len(image),
                6 + 16 * len(SIZES) + len(images),
            )
        )
        images.extend(image)
    (ICON_DIR / "app.ico").write_bytes(struct.pack("<HHH", 0, 1, len(SIZES)) + entries + images)


if __name__ == "__main__":
    main()
