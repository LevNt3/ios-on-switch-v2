// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "geometry.h"

namespace gm20b {

// Whether a triangle list (3*T vertices, T >= 2) or restart-separated triangle strips have strictly disjoint
// triangle interiors under fp32 and subpixel snap slack, inside the X/Y guard band.
inline bool nonOverlappingTriangles(GeometryAnalysis &analysis, bool list)
{
    const DrawGeometry &g = analysis.geometry();
    const uint32_t minCount = list ? 6u : 4u;
    if (!g.bounded || g.count < minCount || g.count > GeometrySnapshot::kMaxVertices)
        return false;
    if (list && (g.count % 3u) != 0)
        return false;
    PixelBox box;
    if (!analysis.bounds(box))
        return false;
    const GeometrySnapshot &snap = analysis.snapshot();
    const uint32_t base = analysis.begin();
    if (base + g.count > snap.points.size())
        return false;

    const double cx = g.viewport.originX + 0.5 * g.viewport.width;
    const double cy = g.viewport.originY + 0.5 * g.viewport.height;
    const double gx = std::min(128.0 * std::fabs(g.viewport.width), 16384.0);
    const double gy = std::min(128.0 * std::fabs(g.viewport.height), 16384.0);
    const auto inGuardBand = [&](const WindowPoint &p) {
        return p.unclipped && std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.slack) &&
               std::fabs(p.x - cx) + p.slack < gx && std::fabs(p.y - cy) + p.slack < gy &&
               std::fabs(p.x) + p.slack < 16384.0 && std::fabs(p.y) + p.slack < 16384.0;
    };
    const size_t cmpBytes = size_t(g.positions.components) * sizeof(float);
    const auto sameVertex = [&](uint32_t i, uint32_t j) {
        return i == j || memcmp(snap.points[i].bits, snap.points[j].bits, cmpBytes) == 0;
    };
    const auto signedArea = [](const WindowPoint &p0, const WindowPoint &p1, const WindowPoint &p2, double &bound) {
        const double dx = p1.x - p0.x, dy = p1.y - p0.y;
        const double ex = p2.x - p0.x, ey = p2.y - p0.y;
        const double s = std::max({p0.slack, p1.slack, p2.slack});
        bound = 2.0 * s * (std::fabs(dx) + std::fabs(dy) + std::fabs(ex) + std::fabs(ey)) + 8.0 * s * s;
        return dx * ey - dy * ex;
    };

    struct Tri {
        uint32_t idx[3];
        double x0, y0, x1, y1;
    };

    std::array<Tri, GeometrySnapshot::kMaxVertices / 3> tris;
    uint32_t triCount = 0;

    const auto pushTri = [&](uint32_t i0, uint32_t i1, uint32_t i2, bool skipDegenerate) -> bool {
        const WindowPoint &p0 = snap.points[i0].at;
        const WindowPoint &p1 = snap.points[i1].at;
        const WindowPoint &p2 = snap.points[i2].at;
        if (!inGuardBand(p0) || !inGuardBand(p1) || !inGuardBand(p2))
            return false;
        if (skipDegenerate && (sameVertex(i0, i1) || sameVertex(i1, i2) || sameVertex(i2, i0)))
            return true;
        if (triCount == tris.size())
            return false;
        tris[triCount++] = {
            {i0, i1, i2},
            std::min({p0.x - p0.slack, p1.x - p1.slack, p2.x - p2.slack}),
            std::min({p0.y - p0.slack, p1.y - p1.slack, p2.y - p2.slack}),
            std::max({p0.x + p0.slack, p1.x + p1.slack, p2.x + p2.slack}),
            std::max({p0.y + p0.slack, p1.y + p1.slack, p2.y + p2.slack}),
        };
        return true;
    };

    if (list) {
        for (uint32_t off = 0; off < g.count; off += 3) {
            if (snap.points[base + off].restart || snap.points[base + off + 1].restart ||
                snap.points[base + off + 2].restart)
                return false;
            if (!pushTri(base + off, base + off + 1, base + off + 2, false))
                return false;
        }
    } else {
        uint32_t i = 0;
        while (i < g.count) {
            while (i < g.count && snap.points[base + i].restart)
                ++i;
            const uint32_t runStart = i;
            while (i < g.count && !snap.points[base + i].restart)
                ++i;
            const uint32_t len = i - runStart;
            if (len < 3)
                continue;
            for (uint32_t k = 0; k + 2 < len; ++k)
                if (!pushTri(base + runStart + k, base + runStart + k + 1, base + runStart + k + 2, len > 4))
                    return false;
        }
        if (!triCount)
            return false;
    }

    const auto edgeSeparates = [&](uint32_t a, uint32_t b, uint32_t c, const Tri &other) -> bool {
        const WindowPoint &p = snap.points[a].at;
        const WindowPoint &q = snap.points[b].at;
        const WindowPoint &r = snap.points[c].at;
        double errR = 0.0;
        const double cR = signedArea(p, q, r, errR);
        if (!std::isfinite(cR) || !std::isfinite(errR) || !(std::fabs(cR) > errR))
            return false;
        const bool rPos = cR > 0.0;
        uint32_t tested = 0;
        for (uint32_t k = 0; k < 3; ++k) {
            const uint32_t w = other.idx[k];
            if (sameVertex(w, a) || sameVertex(w, b))
                continue;
            double errW = 0.0;
            const double cW = signedArea(p, q, snap.points[w].at, errW);
            if (!std::isfinite(cW) || !std::isfinite(errW))
                return false;
            if (rPos ? !(cW < -errW) : !(cW > errW))
                return false;
            ++tested;
        }
        return tested > 0;
    };

    // Two triangles sharing one exact vertex on a grid (e.g. diagonal cells of a 9-patch) can have collinear
    // edges where no triangle edge strictly separates them, while the cone-bisector line through the shared
    // vertex separates both non-shared edges into strictly opposite open half-planes.
    const auto sharedVertexSeparates = [&](const Tri &t0, const Tri &t1) -> bool {
        for (uint32_t i = 0; i < 3; ++i) {
            for (uint32_t j = 0; j < 3; ++j) {
                if (!sameVertex(t0.idx[i], t1.idx[j]))
                    continue;
                const uint32_t v = t0.idx[i];
                const WindowPoint &pv = snap.points[v].at;
                const uint32_t a[2] = {t0.idx[(i + 1) % 3], t0.idx[(i + 2) % 3]};
                const uint32_t b[2] = {t1.idx[(j + 1) % 3], t1.idx[(j + 2) % 3]};
                if (sameVertex(a[0], v) || sameVertex(a[1], v) || sameVertex(b[0], v) || sameVertex(b[1], v))
                    continue;
                const auto unitDir = [&](uint32_t u, double &ux, double &uy) -> bool {
                    const double dx = snap.points[u].at.x - pv.x;
                    const double dy = snap.points[u].at.y - pv.y;
                    const double len = std::hypot(dx, dy);
                    if (!(len > 0.0) || !std::isfinite(len))
                        return false;
                    ux = dx / len;
                    uy = dy / len;
                    return true;
                };
                double ax0, ay0, ax1, ay1, bx0, by0, bx1, by1;
                if (!unitDir(a[0], ax0, ay0) || !unitDir(a[1], ax1, ay1) || !unitDir(b[0], bx0, by0) ||
                    !unitDir(b[1], bx1, by1))
                    continue;
                const double nx = (ax0 + ax1) - (bx0 + bx1);
                const double ny = (ay0 + ay1) - (by0 + by1);
                const double nAbs = std::fabs(nx) + std::fabs(ny);
                if (!(nAbs > 0.0) || !std::isfinite(nAbs))
                    continue;
                const auto side = [&](uint32_t u, bool positive) -> bool {
                    const WindowPoint &pu = snap.points[u].at;
                    const double dot = nx * (pu.x - pv.x) + ny * (pu.y - pv.y);
                    const double err = nAbs * (pu.slack + pv.slack) * (1.0 + 1e-12);
                    return std::isfinite(dot) && std::isfinite(err) && (positive ? dot > err : dot < -err);
                };
                if (side(a[0], true) && side(a[1], true) && side(b[0], false) && side(b[1], false))
                    return true;
            }
        }
        return false;
    };

    const auto separated = [&](const Tri &t0, const Tri &t1) -> bool {
        if (t0.x1 <= t1.x0 || t1.x1 <= t0.x0 || t0.y1 <= t1.y0 || t1.y1 <= t0.y0)
            return true;
        return edgeSeparates(t0.idx[0], t0.idx[1], t0.idx[2], t1) ||
               edgeSeparates(t0.idx[1], t0.idx[2], t0.idx[0], t1) ||
               edgeSeparates(t0.idx[2], t0.idx[0], t0.idx[1], t1) ||
               edgeSeparates(t1.idx[0], t1.idx[1], t1.idx[2], t0) ||
               edgeSeparates(t1.idx[1], t1.idx[2], t1.idx[0], t0) ||
               edgeSeparates(t1.idx[2], t1.idx[0], t1.idx[1], t0) || sharedVertexSeparates(t0, t1);
    };

    for (uint32_t i = 0; i < triCount; ++i)
        for (uint32_t j = i + 1; j < triCount; ++j)
            if (!separated(tris[i], tris[j]))
                return false;
    return true;
}

}  // namespace gm20b
