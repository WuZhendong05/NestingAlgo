"""
Standalone DXF diagnostic visualizer (no project-code dependency).

Faithfully reproduces src/contour discretization math (LINE / ARC / CIRCLE /
ELLIPSE / SPLINE / LWPOLYLINE) and renders an HTML+SVG, optionally overlaying
topology cycle classification captured from a C++ debug run.

Usage:
    python tools/visualize_dxf.py <input.dxf> <out.html>
"""
import sys
import html

kPi = 3.14159265358979323846
kTol = 1e-6


# ─────────────────────────── DXF tokenization ────────────────────────────
def tokenize(path):
    with open(path, "r", encoding="latin-1") as fh:
        lines = fh.read().splitlines()
    pairs = []
    i = 0
    while i + 1 < len(lines):
        pairs.append((lines[i].strip(), lines[i + 1].strip()))
        i += 2
    return pairs


def parse_entities(pairs):
    sec = None
    entities = []
    cur = None
    for c, v in pairs:
        if c == "2" and sec == "SECTION_PENDING":
            sec = "SEC_" + v
            continue
        if c == "0" and v == "SECTION":
            sec = "SECTION_PENDING"
            continue
        if c == "0" and v == "ENDSEC":
            if cur:
                entities.append(cur)
                cur = None
            sec = None
            continue
        if c == "0" and sec == "SEC_ENTITIES":
            if cur:
                entities.append(cur)
            cur = {"type": v}
            continue
        if cur is not None and sec == "SEC_ENTITIES":
            cur.setdefault(c, []).append(v)
    if cur:
        entities.append(cur)
    return entities


def num(s):
    try:
        return float(s)
    except Exception:
        return 0.0


# ─────────────────────── discretization (port of C++) ────────────────────
def append_distinct(points, p):
    if not points or abs(points[-1][0] - p[0]) > kTol or abs(points[-1][1] - p[1]) > kTol:
        points.append(p)


def sample_arc(cx, cy, r, start_deg, end_deg, ccw=True, step_deg=2.0):
    s = start_deg * kPi / 180.0
    e = end_deg * kPi / 180.0
    delta = e - s
    if ccw:
        while delta <= 0:
            delta += 2 * kPi
    else:
        while delta >= 0:
            delta -= 2 * kPi
    n = max(1, int(abs(delta) / (step_deg * kPi / 180.0)))
    pts = []
    for i in range(n + 1):
        a = s + delta * i / n
        pts.append((cx + r * math.cos(a), cy + r * math.sin(a)))
    return pts


def sample_ellipse(cx, cy, mx, my, ratio, start_p, end_p, ccw=True):
    R = math.hypot(mx, my)
    minor = (-mx * ratio, my * ratio)
    delta = end_p - start_p
    if ccw:
        while delta <= 0:
            delta += 2 * kPi
    else:
        while delta >= 0:
            delta -= 2 * kPi
    n = max(16, int(abs(delta) / (kPi / 32)))
    pts = []
    for i in range(n + 1):
        t = start_p + delta * i / n
        pts.append((
            cx + mx * math.cos(t) + minor[0] * math.sin(t),
            cy + my * math.cos(t) + minor[1] * math.sin(t),
        ))
    return pts


def catmull(p0, p1, p2, p3, t):
    t2, t3 = t * t, t * t * t
    return (
        0.5 * (2 * p1[0] + (-p0[0] + p2[0]) * t +
               (2 * p0[0] - 5 * p1[0] + 4 * p2[0] - p3[0]) * t2 +
               (-p0[0] + 3 * p1[0] - 3 * p2[0] + p3[0]) * t3),
        0.5 * (2 * p1[1] + (-p0[1] + p2[1]) * t +
               (2 * p0[1] - 5 * p1[1] + 4 * p2[1] - p3[1]) * t2 +
               (-p0[1] + 3 * p1[1] - 3 * p2[1] + p3[1]) * t3),
    )


def sample_spline(degree, closed, control_points):
    # Mirrors semantic_contour_utils.h sample_spline_points (Catmull-Rom,
    # knots/weights intentionally ignored, matching current C++ behavior).
    if len(control_points) <= 2:
        return list(control_points)
    n = len(control_points)

    def gp(idx):
        if closed:
            return control_points[idx % n]
        if idx < 0:
            return control_points[0]
        if idx >= n:
            return control_points[-1]
        return control_points[idx]

    sps = max(8, degree * 4)
    seg = n if closed else n - 1
    pts = []
    for s in range(seg):
        for k in range(sps):
            if s > 0 and k == 0:
                continue
            append_distinct(pts, catmull(gp(s - 1), gp(s), gp(s + 1), gp(s + 2), k / sps))
    append_distinct(pts, control_points[-1])
    return pts


def bulge_segment(p0, p1, bulge):
    chord = math.hypot(p1[0] - p0[0], p1[1] - p0[1])
    if chord <= kTol or abs(bulge) <= 1e-9:
        return [p0, p1]
    ab = abs(bulge)
    center_off = chord * (1 - ab * ab) / (4 * bulge)
    radius = chord * (1 + ab * ab) / (4 * ab)
    mid = ((p0[0] + p1[0]) / 2, (p0[1] + p1[1]) / 2)
    nx, ny = -(p1[1] - p0[1]) / chord, (p1[0] - p0[0]) / chord
    cx = mid[0] + nx * center_off
    cy = mid[1] + ny * center_off
    sa = math.atan2(p0[1] - cy, p0[0] - cx)
    ea = sa + 4 * math.atan(bulge)
    return sample_arc(cx, cy, radius, sa * 180 / kPi, ea * 180 / kPi, bulge >= 0, step_deg=2.0)


def discretize(e):
    """Return list of polylines (each a list of (x,y)) for one entity dict."""
    t = e["type"]
    if t == "LINE":
        return [[(num(e["10"][0]), num(e["20"][0])), (num(e["11"][0]), num(e["21"][0]))]]
    if t == "CIRCLE":
        return [sample_arc(num(e["10"][0]), num(e["20"][0]), num(e["40"][0]), 0, 360, True)]
    if t == "ARC":
        return [sample_arc(num(e["10"][0]), num(e["20"][0]), num(e["40"][0]),
                           num(e["50"][0]), num(e["51"][0]), True)]
    if t == "ELLIPSE":
        sp = num(e["41"][0]) if e.get("41") else 0.0
        ep = num(e["42"][0]) if e.get("42") else 2 * kPi
        return [sample_ellipse(num(e["10"][0]), num(e["20"][0]),
                               num(e["11"][0]), num(e["21"][0]), num(e["40"][0]), sp, ep)]
    if t == "SPLINE":
        deg = int(num(e["71"][0])) if e.get("71") else 3
        flag = int(num(e["70"][0])) if e.get("70") else 0
        xs = [num(x) for x in e.get("10", [])]
        ys = [num(y) for y in e.get("20", [])]
        cps = list(zip(xs, ys))
        return [sample_spline(deg, (flag & 1) != 0, cps)]
    if t in ("LWPOLYLINE", "POLYLINE"):
        xs = [num(x) for x in e.get("10", [])]
        ys = [num(y) for y in e.get("20", [])]
        bulges = [num(b) for b in e.get("42", [])]
        closed = (int(num(e["70"][0])) & 1) != 0 if e.get("70") else False
        verts = list(zip(xs, ys))
        pts = []
        if len(verts) > 1:
            seg = len(verts) if closed else len(verts) - 1
            for i in range(seg):
                a = verts[i]
                b = verts[(i + 1) % len(verts)]
                bl = bulges[i] if i < len(bulges) else 0.0
                seg_pts = bulge_segment(a, b, bl) if abs(bl) > 1e-9 else [a, b]
                for p in seg_pts:
                    append_distinct(pts, p)
        return [pts] if pts else []
    return []


# ─────────────────────────────── render ──────────────────────────────────
import math

# Captured from a C++ topology_builder debug run on TX60001962-251229.dxf
CYCLES = [
    {"i": 0, "kind": "OUTER",   "area": 2470.1570, "npts": 126,
     "bbox": (467.450, 470.000, 517.550, 530.000)},
    {"i": 1, "kind": "hole",    "area": 2105.9991, "npts": 136,
     "bbox": (482.450, 470.000, 517.550, 530.000)},
    {"i": 2, "kind": "discard", "area":  364.1579, "npts":  65,
     "bbox": (467.450, 470.000, 482.450, 495.000)},
    {"i": 3, "kind": "OUTER",   "area":   40.6091, "npts":  51,
     "bbox": (524.550, 477.500, 529.050, 487.500)},
    {"i": 4, "kind": "hole",    "area":   40.6091, "npts":  51,
     "bbox": (470.950, 477.500, 475.450, 487.500)},
]

KIND_STYLE = {
    "OUTER":   ("#16a34a", "外轮廓 (outer)"),
    "hole":    ("#dc2626", "内孔 (hole)"),
    "discard": ("#9ca3af", "丢弃环 (discard)"),
}


def render(input_dxf, out_html):
    entities = parse_entities(tokenize(input_dxf))
    polylines = []   # list of (entity_type, pts)
    type_counts = {}
    for e in entities:
        if e["type"] in ("VIEWPORT", "POINT", "TEXT", "MTEXT", "INSERT", "HATCH", "DIMENSION"):
            continue
        for poly in discretize(e):
            if len(poly) >= 2:
                polylines.append((e["type"], poly))
                type_counts[e["type"]] = type_counts.get(e["type"], 0) + 1

    # bbox of all geometry + cycle overlays
    xs, ys = [], []
    for _, pts in polylines:
        for p in pts:
            xs.append(p[0]); ys.append(p[1])
    for c in CYCLES:
        bx0, by0, bx1, by1 = c["bbox"]
        xs += [bx0, bx1]; ys += [by0, by1]
    if not xs:
        print("no geometry"); return 1
    minx, maxx = min(xs), max(xs)
    miny, maxy = min(ys), max(ys)
    pad = max(maxx - minx, maxy - miny) * 0.06 + 1.0
    minx -= pad; maxx += pad; miny -= pad; maxy += pad
    W = maxx - minx
    H = maxy - miny
    scale = 14.0  # px per mm
    svgW = W * scale
    svgH = H * scale

    def tx(x):
        return (x - minx) * scale

    def ty(y):
        return (maxy - y) * scale  # flip Y

    # geometry polylines (thin), colored by entity type
    ent_color = {"LINE": "#94a3b8", "ARC": "#60a5fa", "CIRCLE": "#60a5fa",
                 "ELLIPSE": "#a78bfa", "SPLINE": "#f59e0b",
                 "LWPOLYLINE": "#64748b", "POLYLINE": "#64748b"}
    geom_svg = []
    for et, pts in polylines:
        col = ent_color.get(et, "#475569")
        d = "M " + " L ".join(f"{tx(p[0]):.2f} {ty(p[1]):.2f}" for p in pts)
        w = 1.6 if et == "SPLINE" else 1.1
        geom_svg.append(f'<path d="{d}" fill="none" stroke="{col}" stroke-width="{w}"/>')

    # cycle overlays: bbox rect + label
    overlay_svg = []
    for c in CYCLES:
        col, label = KIND_STYLE[c["kind"]]
        bx0, by0, bx1, by1 = c["bbox"]
        x, y = tx(bx0), ty(by1)
        w, h = (bx1 - bx0) * scale, (by1 - by0) * scale
        dash = {"OUTER": "", "hole": "6 4", "discard": "2 3"}[c["kind"]]
        fw = 2.2 if c["kind"] == "OUTER" else 1.6
        fill = "none"
        if c["kind"] == "OUTER" and c["area"] < 100:   # the stray small outer
            fill = col
            fill_op = "0.10"
        else:
            fill_op = "0"
        overlay_svg.append(
            f'<rect x="{x:.2f}" y="{y:.2f}" width="{w:.2f}" height="{h:.2f}" '
            f'fill="{fill}" fill-opacity="{fill_op}" stroke="{col}" '
            f'stroke-width="{fw}" stroke-dasharray="{dash}"/>')
        txt = (f'cycle{c["i"]} {label}  area={c["area"]:.1f}  npts={c["npts"]}')
        overlay_svg.append(
            f'<text x="{x + 3:.2f}" y="{y + 12:.2f}" font-size="9" '
            f'font-family="monospace" fill="{col}">{html.escape(txt)}</text>')

    # legend
    legend_items = []
    for et, cnt in sorted(type_counts.items()):
        col = ent_color.get(et, "#475569")
        legend_items.append(
            f'<span style="margin-right:14px"><span style="display:inline-block;'
            f'width:18px;height:3px;background:{col};vertical-align:middle;'
            f'margin-right:4px"></span>{html.escape(et)}×{cnt}</span>')
    for kind, (col, label) in KIND_STYLE.items():
        dash = {"OUTER": "", "hole": "6 4", "discard": "2 3"}[kind]
        legend_items.append(
            f'<span style="margin-right:14px"><span style="display:inline-block;'
            f'width:18px;height:0;border-top:{3 if kind=="OUTER" else 2}px '
            f'{("solid" if not dash else "dashed")} {col};vertical-align:middle;'
            f'margin-right:4px"></span>{html.escape(label)}</span>')
    legend = "".join(legend_items)

    n_outer = sum(1 for c in CYCLES if c["kind"] == "OUTER")
    n_hole = sum(1 for c in CYCLES if c["kind"] == "hole")
    fail = n_outer != 1

    doc = f"""<!DOCTYPE html>
<html lang="zh-CN"><head><meta charset="utf-8">
<title>DXF 可视化 — {html.escape(input_dxf)}</title>
<style>
 body{{font-family:Segoe UI,Arial,sans-serif;margin:20px;background:#0b1220;color:#e5e7eb}}
 h1{{font-size:18px;margin:0 0 6px}}
 .meta{{color:#9ca3af;font-size:13px;margin-bottom:10px}}
 .legend{{background:#111827;border:1px solid #1f2937;border-radius:6px;
   padding:8px 12px;font-size:12px;margin-bottom:10px}}
 .panel{{background:#0f172a;border:1px solid #1f2937;border-radius:8px;
   padding:10px;display:inline-block}}
 .badge{{display:inline-block;padding:2px 8px;border-radius:4px;font-weight:600}}
 .pass{{background:#14532d;color:#4ade80}}
 .fail{{background:#7f1d1d;color:#fca5a5}}
 svg{{display:block;background:#020617;border:1px solid #1f2937}}
</style></head><body>
<h1>DXF 预处理可视化</h1>
<div class="meta">文件: {html.escape(input_dxf)}<br>
实体计数: {html.escape(", ".join(f"{k}×{v}" for k,v in sorted(type_counts.items()))) or "无"}<br>
拓扑结果: 外轮廓 <b>{n_outer}</b> · 内孔 <b>{n_hole}</b> ·
<span class="badge {'fail' if fail else 'pass'}">
 {'FAIL outer_contours≠1' if fail else 'PASS'}</span></div>
<div class="legend">{legend}</div>
<div class="panel">
<svg width="{svgW:.0f}" height="{svgH:.0f}" viewBox="0 0 {svgW:.2f} {svgH:.2f}">
 {''.join(geom_svg)}
 {''.join(overlay_svg)}
</svg>
</div>
<p style="color:#9ca3af;font-size:12px;margin-top:10px">说明：细线为原始图元离散化结果（与 C++ 预处理一致的解析/采样逻辑）；
彩色矩形为拓扑分类（实线=外轮廓，红色虚线=内孔，灰色点线=丢弃的中间环）。
橙色填充的小外轮廓 cycle3 即导致 outer_contours=2 的孤立环（位于主轮廓右侧，未与之相连）。</p>
</body></html>
"""
    with open(out_html, "w", encoding="utf-8") as fh:
        fh.write(doc)
    print(f"entities: {type_counts}")
    print(f"polylines: {len(polylines)}  outer={n_outer} hole={n_hole}")
    print(f"HTML written: {out_html}")
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 3:
        print("Usage: python visualize_dxf.py <input.dxf> <out.html>")
        sys.exit(2)
    sys.exit(render(sys.argv[1], sys.argv[2]))
