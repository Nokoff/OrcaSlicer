#pragma once

#include <vector>

#include "MeshBoolean.hpp"
#include "Point.hpp"
#include "TriangleMesh.hpp"

namespace Slic3r {

// Cutters for the Mesh Boolean brush: closed tubes swept along a stroke of
// surface points. The stroke is smoothed over the brush radius first, because
// points sampled from a bumpy surface tilt neighbouring rings into each other
// and a self-intersecting cutter makes the Boolean fail. A stroke that turns
// tighter than the brush or doubles back still overlaps itself, so it is split
// into pieces that are each free of self-intersections; subtract them in turn
// with subtract_brush_cutters(). A click (one point) gives a single sphere.
std::vector<TriangleMesh> make_brush_stroke_cutters(const std::vector<Vec3d> &stroke, double radius);

// Subtracts each cutter from source in turn. Face provenance in result refers to
// source, as for a single MeshBoolean::mcut::make_boolean() call.
bool subtract_brush_cutters(const TriangleMesh &source, const std::vector<TriangleMesh> &cutters,
                            MeshBoolean::mcut::BooleanResult &result);

// The material subtract_brush_cutters() takes away: source clipped to the cutters. Each cutter is
// clipped against what the earlier ones left, so the pieces do not overlap. Face provenance refers
// to source. An empty mesh with a true return means the cutters touch nothing.
bool intersect_brush_cutters(const TriangleMesh &source, const std::vector<TriangleMesh> &cutters,
                             MeshBoolean::mcut::BooleanResult &result);

// True if a difference took nothing away: no face came from the cutter and every source face is still there.
bool difference_left_source_unchanged(const TriangleMesh &source, const MeshBoolean::mcut::BooleanResult &result);

// Stroke resampled at even spacing and smoothed over the brush radius. Exposed for tests.
std::vector<Vec3d> smooth_brush_path(const std::vector<Vec3d> &stroke, double radius);

// Swept tube with flat end caps along an already smoothed path. Exposed for tests.
indexed_triangle_set its_make_brush_tube(const std::vector<Vec3d> &path, double radius);

} // namespace Slic3r
