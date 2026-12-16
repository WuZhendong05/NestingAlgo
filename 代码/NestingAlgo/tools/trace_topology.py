"""
Reproduce topology_builder.cpp half-edge tracing in Python to see exactly how
the single connected part fragments into multiple cycles. Feeds the same
discretized segments the C++ uses.
"""
import math
from visualize_dxf import tokenize, parse_entities, discretize

kPi = 3.14159265358979323846


def build_segments(input_dxf):
    entities = parse_entities(tokenize(input_dxf))
    segs = []  # list of (ax, ay, bx, by)
    for e in entities:
        if e["type"] in ("VIEWPORT", "POINT", "TEXT", "MTEXT", "INSERT", "HATCH", "DIMENSION"):
            continue
        for poly in discretize(e):
            for i in range(len(poly) - 1):
                segs.append((poly[i][0], poly[i][1], poly[i + 1][0], poly[i + 1][1]))
    return segs


def trace(input_dxf):
    rawSegs = build_segments(input_dxf)
    # snap to 1e-3 grid (same as C++)
    def snap(p):
        return (round(p[0] * 1e3), round(p[1] * 1e3))
    snapToIdx = {}
    verts = []

    def getVert(p):
        k = snap(p)
        if k in snapToIdx:
            return snapToIdx[k]
        idx = len(verts)
        snapToIdx[k] = idx
        verts.append(p)
        return idx

    halfEdges = []  # (start, end, twin, next, outAngle)
    vertexMap = []
    for (ax, ay, bx, by) in rawSegs:
        u = getVert((ax, ay))
        v = getVert((bx, by))
        if u == v:
            continue
        while len(vertexMap) <= max(u, v):
            vertexMap.append([])
        af = math.atan2(verts[v][1] - verts[u][1], verts[v][0] - verts[u][0])
        if af < 0:
            af += 2 * kPi
        ab = math.atan2(verts[u][1] - verts[v][1], verts[u][0] - verts[v][0])
        if ab < 0:
            ab += 2 * kPi
        fwd = len(halfEdges)
        halfEdges.append([u, v, fwd + 1, -1, af, False, False])  # +used,pruned
        bwd = len(halfEdges)
        halfEdges.append([v, u, fwd, -1, ab, False, False])
        vertexMap[u].append(fwd)
        vertexMap[v].append(bwd)

    # sort outgoing by angle
    for edges in vertexMap:
        edges.sort(key=lambda ei: (halfEdges[ei][4], ))

    # connect next (outermost turn = previous of twin)
    for i in range(len(vertexMap)):
        for ei in vertexMap[i]:
            tv = halfEdges[ei][1]
            if tv >= len(vertexMap) or not vertexMap[tv]:
                continue
            tp = -1
            for k in range(len(vertexMap[tv])):
                if vertexMap[tv][k] == halfEdges[ei][2]:
                    tp = k
                    break
            if tp != -1:
                np = (tp - 1) % len(vertexMap[tv])
                halfEdges[ei][3] = vertexMap[tv][np]

    # trace cycles
    cycles = []
    for i in range(len(halfEdges)):
        if halfEdges[i][5] or halfEdges[i][6]:
            continue
        usedList = []
        path = []
        cur = i
        start = cur
        closed = False
        while True:
            if halfEdges[cur][5] or halfEdges[cur][6]:
                break
            usedList.append(cur)
            path.append(verts[halfEdges[cur][0]])
            nxt = halfEdges[cur][3]
            if nxt < 0 or nxt >= len(halfEdges):
                break
            overlap = any(nxt == halfEdges[uid][2] for uid in usedList)
            if overlap:
                break
            if nxt == start or halfEdges[nxt][1] == halfEdges[start][0]:
                if halfEdges[start][2] == nxt:
                    break
                closed = True
                for uid in usedList:
                    halfEdges[uid][5] = True
                halfEdges[nxt][5] = True
                path.append(verts[halfEdges[nxt][0]])
                path.append(verts[halfEdges[nxt][1]])
                break
            cur = nxt
        if not closed or len(path) < 3:
            continue
        sa = 0.0
        for k in range(len(path)):
            a = path[k]; b = path[(k + 1) % len(path)]
            sa += a[0] * b[1] - b[0] * a[1]
        sa *= 0.5
        if abs(sa) < 1e-6:
            continue
        if sa < 0:
            path.reverse()
            sa = -sa
        cycles.append((path, sa))

    cycles.sort(key=lambda c: -c[1])
    print(f"rawSegs={len(rawSegs)} verts={len(verts)} halfEdges={len(halfEdges)} cycles={len(cycles)}")
    for idx, (path, area) in enumerate(cycles):
        xs = [p[0] for p in path]; ys = [p[1] for p in path]
        print(f"\n[cycle {idx}] area={area:.2f} npts={len(path)} "
              f"x[{min(xs):.2f},{max(xs):.2f}] y[{min(ys):.2f},{max(ys):.2f}]")
        # show first 30 turning points to see the path shape
        print("  path:", " -> ".join(f"({p[0]:.1f},{p[1]:.1f})" for p in path[:40]))


if __name__ == "__main__":
    import sys
    trace(sys.argv[1])
