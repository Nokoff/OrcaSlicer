#include "BrushStroke.hpp"

#include <algorithm>
#include <cmath>

#include "MeshBoolean.hpp"

namespace Slic3r {

namespace {

// Point at arc length s along a polyline with cumulative lengths `arc`.
Vec3d point_at(const std::vector<Vec3d> &pts, const std::vector<double> &arc, double s)
{
    if (s <= 0.)
        return pts.front();
    if (s >= arc.back())
        return pts.back();
    const size_t i = size_t(std::upper_bound(arc.begin(), arc.end(), s) - arc.begin());
    const double len = arc[i] - arc[i - 1];
    const double t   = len > 0. ? (s - arc[i - 1]) / len : 0.;
    return pts[i - 1] + t * (pts[i] - pts[i - 1]);
}

std::vector<double> arc_lengths(const std::vector<Vec3d> &pts)
{
    std::vector<double> arc(pts.size(), 0.);
    for (size_t i = 1; i < pts.size(); ++i)
        arc[i] = arc[i - 1] + (pts[i] - pts[i - 1]).norm();
    return arc;
}

// Evenly spaced samples, both ends included.
std::vector<Vec3d> resample(const std::vector<Vec3d> &pts, double spacing)
{
    const std::vector<double> arc = arc_lengths(pts);
    const int n = std::max(1, int(std::ceil(arc.back() / spacing)));
    std::vector<Vec3d> out;
    out.reserve(n + 1);
    for (int i = 0; i <= n; ++i)
        out.emplace_back(point_at(pts, arc, arc.back() * double(i) / n));
    return out;
}

Vec3d any_perpendicular(const Vec3d &t)
{
    const Vec3d axis = std::abs(t.x()) < 0.6 ? Vec3d::UnitX() : std::abs(t.y()) < 0.6 ? Vec3d::UnitY() : Vec3d::UnitZ();
    return t.cross(axis).normalized();
}

indexed_triangle_set sphere_at(double radius, const Vec3d &center, double fa)
{
    indexed_triangle_set sphere = its_make_sphere(radius, fa);
    const Vec3f offset = center.cast<float>();
    for (stl_vertex &v : sphere.vertices)
        v += offset;
    return sphere;
}

} // namespace

std::vector<Vec3d> smooth_brush_path(const std::vector<Vec3d> &stroke, double radius)
{
    std::vector<Vec3d> pts;
    pts.reserve(stroke.size());
    for (const Vec3d &p : stroke)
        if (pts.empty() || (p - pts.back()).squaredNorm() > 1e-12)
            pts.push_back(p);
    if (pts.size() < 2 || !(radius > 0.))
        return pts;

    const double length = arc_lengths(pts).back();
    // Fine samples, then a moving average over the brush radius. The window keeps
    // its full width at the ends (clamped to the end sample): a shrinking window
    // leaves the end rings following every bump, and the ends only move inward
    // by a fraction of the radius.
    const std::vector<Vec3d> fine = resample(pts, std::min(radius * 0.25, length * 0.25));
    const double step  = length / double(fine.size() - 1);
    const int    reach = std::max(1, int(std::floor(radius / step + 1e-9)));
    const int    last  = int(fine.size()) - 1;
    std::vector<Vec3d> smoothed(fine.size());
    for (int i = 0; i <= last; ++i) {
        Vec3d sum = Vec3d::Zero();
        for (int j = -reach; j <= reach; ++j)
            sum += fine[size_t(std::clamp(i + j, 0, last))];
        smoothed[size_t(i)] = sum / double(2 * reach + 1);
    }
    std::vector<Vec3d> path = resample(smoothed, radius * 0.4);
    path.erase(std::unique(path.begin(), path.end(),
                           [](const Vec3d &a, const Vec3d &b) { return (a - b).squaredNorm() <= 1e-12; }),
               path.end());
    return path;
}

indexed_triangle_set its_make_brush_tube(const std::vector<Vec3d> &path, double radius)
{
    if (path.empty() || !(radius > 0.))
        return {};
    if (path.size() == 1)
        return sphere_at(radius, path.front(), PI / 24.);

    constexpr int ring_segments = 16;
    const size_t  n             = path.size();
    std::vector<Vec3d> tangents(n);
    for (size_t i = 0; i < n; ++i) {
        const Vec3d t = path[std::min(i + 1, n - 1)] - path[i == 0 ? 0 : i - 1];
        tangents[i]   = t.squaredNorm() > 1e-18 ? Vec3d(t.normalized()) : (i > 0 ? tangents[i - 1] : Vec3d(Vec3d::UnitZ()));
    }

    indexed_triangle_set its;
    its.vertices.reserve(n * ring_segments + 2);
    its.indices.reserve((n - 1) * ring_segments * 2 + ring_segments * 2);
    // Parallel transport keeps each ring's orientation close to the previous
    // one, so the quads between rings never twist.
    Vec3d u = any_perpendicular(tangents.front());
    for (size_t i = 0; i < n; ++i) {
        const Vec3d &t = tangents[i];
        u = u - u.dot(t) * t;
        u = u.squaredNorm() > 1e-12 ? Vec3d(u.normalized()) : any_perpendicular(t);
        const Vec3d v = t.cross(u).normalized();
        for (int j = 0; j < ring_segments; ++j) {
            const double angle = 2. * PI * double(j) / ring_segments;
            its.vertices.emplace_back((path[i] + radius * (std::cos(angle) * u + std::sin(angle) * v)).cast<float>());
        }
    }
    for (size_t i = 0; i + 1 < n; ++i)
        for (int j = 0; j < ring_segments; ++j) {
            const int next = (j + 1) % ring_segments;
            const int a    = int(i * ring_segments) + j;
            const int b    = int(i * ring_segments) + next;
            const int c    = int((i + 1) * ring_segments) + next;
            const int d    = int((i + 1) * ring_segments) + j;
            its.indices.emplace_back(a, b, c);
            its.indices.emplace_back(a, c, d);
        }
    const int start_center = int(its.vertices.size());
    its.vertices.emplace_back(path.front().cast<float>());
    const int end_center = int(its.vertices.size());
    its.vertices.emplace_back(path.back().cast<float>());
    const int end_ring = int((n - 1) * ring_segments);
    for (int j = 0; j < ring_segments; ++j) {
        const int next = (j + 1) % ring_segments;
        its.indices.emplace_back(start_center, next, j);
        its.indices.emplace_back(end_center, end_ring + j, end_ring + next);
    }
    return its;
}

namespace {

bool self_intersects(const TriangleMesh &mesh)
{
    try {
        return MeshBoolean::cgal::does_self_intersect(mesh);
    } catch (...) {
        return true;
    }
}

// Tube over path[first..last]. Ends that meet another piece are pushed a little
// past the joint along the path, so neighbouring pieces overlap instead of
// meeting cap to cap: coincident or coplanar faces make the Boolean fail.
TriangleMesh tube_between(const std::vector<Vec3d> &path, size_t first, size_t last, double radius, bool extend_front, bool extend_back)
{
    std::vector<Vec3d> piece(path.begin() + first, path.begin() + last + 1);
    const double overlap = radius * 0.3;
    if (extend_front)
        piece.front() -= (piece[1] - piece[0]).normalized() * overlap;
    if (extend_back)
        piece.back() += (piece[piece.size() - 1] - piece[piece.size() - 2]).normalized() * overlap;
    return TriangleMesh(its_make_brush_tube(piece, radius));
}

} // namespace

std::vector<TriangleMesh> make_brush_stroke_cutters(const std::vector<Vec3d> &stroke, double radius)
{
    if (stroke.empty() || !(radius > 0.))
        return {};
    const std::vector<Vec3d> path = smooth_brush_path(stroke, radius);
    if (path.size() < 2)
        return { TriangleMesh(sphere_at(radius, stroke.front(), PI / 24.)) };

    std::vector<TriangleMesh> pieces;
    size_t first = 0;
    const size_t last = path.size() - 1;
    while (true) {
        // Every other piece is slightly thinner so that where pieces overlap their
        // walls never coincide.
        const double piece_radius = pieces.size() % 2 == 0 ? radius : radius * 0.95;
        const bool   joined_front = first > 0;
        TriangleMesh rest = tube_between(path, first, last, piece_radius, joined_front, false);
        if (!self_intersects(rest)) {
            pieces.push_back(std::move(rest));
            break;
        }
        // Longest clean prefix; a one-segment tube is straight and always clean.
        size_t clean = first + 1, dirty = last;
        while (dirty - clean > 1) {
            const size_t mid = (clean + dirty) / 2;
            if (self_intersects(tube_between(path, first, mid, piece_radius, joined_front, true)))
                dirty = mid;
            else
                clean = mid;
        }
        pieces.push_back(tube_between(path, first, clean, piece_radius, joined_front, true));
        first = clean;
        if (first >= last)
            break;
    }
    return pieces;
}

// result was computed from the mesh of previous; make its provenance refer to the source of previous.
static void trace_to_source(MeshBoolean::mcut::BooleanResult &result, const MeshBoolean::mcut::BooleanResult &previous)
{
    for (size_t face = 0; face < result.source_faces.size(); ++face) {
        if (!result.source_faces[face])
            continue;
        const size_t id = result.source_face_ids[face];
        const bool known = id < previous.source_faces.size();
        result.source_faces[face]    = known ? previous.source_faces[id] : 0;
        result.source_face_ids[face] = known ? previous.source_face_ids[id] : MeshBoolean::mcut::no_source_face;
    }
}

bool subtract_brush_cutters(const TriangleMesh &source, const std::vector<TriangleMesh> &cutters,
                            MeshBoolean::mcut::BooleanResult &result)
{
    using namespace MeshBoolean::mcut;
    result = {};
    if (cutters.empty())
        return false;
    if (!make_boolean(source, cutters.front(), result, "A_NOT_B"))
        return false;
    for (size_t i = 1; i < cutters.size() && !result.mesh.empty(); ++i) {
        BooleanResult next;
        if (!make_boolean(result.mesh, cutters[i], next, "A_NOT_B"))
            return false;
        // Faces of the previous result trace back through it to the original source.
        trace_to_source(next, result);
        result = std::move(next);
    }
    return true;
}

bool intersect_brush_cutters(const TriangleMesh &source, const std::vector<TriangleMesh> &cutters,
                             MeshBoolean::mcut::BooleanResult &result)
{
    using namespace MeshBoolean::mcut;
    result = {};
    if (cutters.empty())
        return false;
    indexed_triangle_set merged;
    BooleanResult remaining; // What the earlier cutters left; unused for the first one.
    for (size_t i = 0; i < cutters.size(); ++i) {
        const TriangleMesh &target = i == 0 ? source : remaining.mesh;
        if (target.empty())
            break;
        BooleanResult piece;
        if (!make_boolean(target, cutters[i], piece, "INTERSECTION"))
            return false;
        if (i > 0)
            trace_to_source(piece, remaining);
        its_merge(merged, piece.mesh.its);
        result.source_faces.insert(result.source_faces.end(), piece.source_faces.begin(), piece.source_faces.end());
        result.source_face_ids.insert(result.source_face_ids.end(), piece.source_face_ids.begin(), piece.source_face_ids.end());
        if (i + 1 < cutters.size()) {
            BooleanResult rest;
            if (!make_boolean(target, cutters[i], rest, "A_NOT_B"))
                return false;
            if (i > 0)
                trace_to_source(rest, remaining);
            remaining = std::move(rest);
        }
    }
    result.mesh = TriangleMesh(std::move(merged));
    return result.source_faces.size() == result.mesh.its.indices.size();
}

bool difference_left_source_unchanged(const TriangleMesh &source, const MeshBoolean::mcut::BooleanResult &result)
{
    if (std::find(result.source_faces.begin(), result.source_faces.end(), uint8_t(0)) != result.source_faces.end())
        return false;
    std::vector<bool> kept(source.its.indices.size(), false);
    for (size_t id : result.source_face_ids)
        if (id < kept.size())
            kept[id] = true;
    return std::find(kept.begin(), kept.end(), false) == kept.end();
}

} // namespace Slic3r