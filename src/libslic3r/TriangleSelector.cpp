#include "TriangleSelector.hpp"
#include "Model.hpp"
#include "AABBTreeIndirect.hpp"

#include <boost/container/small_vector.hpp>
#include <boost/log/trivial.hpp>
#include <atomic>
#include <cstddef>
#include <limits>
#include <map>
#include <numeric>
#include <queue>
#include <unordered_map>
#include <tbb/enumerable_thread_specific.h>
#include <tbb/parallel_for.h>
#include <tbb/task_arena.h>

#ifndef NDEBUG
//    #define EXPENSIVE_DEBUG_CHECKS
#endif // NDEBUG

namespace Slic3r {

// Check if the line is whole inside the sphere, or it is partially inside (intersecting) the sphere.
// Inspired by Christer Ericson's Real-Time Collision Detection, pp. 177-179.
static bool test_line_inside_sphere(const Vec3f &line_a, const Vec3f &line_b, const Vec3f &sphere_p, const float sphere_radius)
{
    const float sphere_radius_sqr = Slic3r::sqr(sphere_radius);
    const Vec3f line_dir          = line_b - line_a;   // n
    const Vec3f origins_diff      = line_a - sphere_p; // m

    const float m_dot_m           = origins_diff.dot(origins_diff);
    // Check if any of the end-points of the line is inside the sphere.
    if (m_dot_m <= sphere_radius_sqr || (line_b - sphere_p).squaredNorm() <= sphere_radius_sqr)
        return true;

    // Check if the infinite line is going through the sphere.
    const float n_dot_n = line_dir.dot(line_dir);
    const float m_dot_n = origins_diff.dot(line_dir);

    const float eq_a    = n_dot_n;
    const float eq_b    = m_dot_n;
    const float eq_c    = m_dot_m - sphere_radius_sqr;

    const float discr = eq_b * eq_b - eq_a * eq_c;
    // A negative discriminant corresponds to the infinite line infinite not going through the sphere.
    if (discr < 0.f)
        return false;

    // Check if the finite line is going through the sphere.
    const float discr_sqrt = std::sqrt(discr);
    const float t1         = (-eq_b - discr_sqrt) / eq_a;
    if (0.f <= t1 && t1 <= 1.f)
        return true;

    const float t2 = (-eq_b + discr_sqrt) / eq_a;
    if (0.f <= t2 && t2 <= 1.f && discr_sqrt > 0.f)
        return true;

    return false;
}

// Check if the line is whole inside the finite cylinder, or it is partially inside (intersecting) the finite cylinder.
// Inspired by Christer Ericson's Real-Time Collision Detection, pp. 194-198.
static bool test_line_inside_cylinder(const Vec3f &line_a, const Vec3f &line_b, const Vec3f &cylinder_P, const Vec3f &cylinder_Q, const float cylinder_radius)
{
    assert(cylinder_P != cylinder_Q);
    const Vec3f cylinder_dir                    = cylinder_Q - cylinder_P; // d
    auto        is_point_inside_finite_cylinder = [&cylinder_P, &cylinder_Q, &cylinder_radius, &cylinder_dir](const Vec3f &pt) {
        const Vec3f first_center_diff  = cylinder_P - pt;
        const Vec3f second_center_diff = cylinder_Q - pt;
        // First, check if the point pt is laying between planes defined by cylinder_p and cylinder_q.
        // Then check if it is inside the cylinder between cylinder_p and cylinder_q.
        return first_center_diff.dot(cylinder_dir) <= 0 && second_center_diff.dot(cylinder_dir) >= 0 &&
               (first_center_diff.cross(cylinder_dir).norm() / cylinder_dir.norm()) <= cylinder_radius;
    };

    // Check if any of the end-points of the line is inside the cylinder.
    if (is_point_inside_finite_cylinder(line_a) || is_point_inside_finite_cylinder(line_b))
       return true;

    // Check if the line is going through the cylinder.
    const Vec3f origins_diff = line_a - cylinder_P;     // m
    const Vec3f line_dir     = line_b - line_a;         // n

    const float m_dot_d = origins_diff.dot(cylinder_dir);
    const float n_dot_d = line_dir.dot(cylinder_dir);
    const float d_dot_d = cylinder_dir.dot(cylinder_dir);

    const float n_dot_n = line_dir.dot(line_dir);
    const float m_dot_n = origins_diff.dot(line_dir);
    const float m_dot_m = origins_diff.dot(origins_diff);

    const float eq_a    = d_dot_d * n_dot_n - n_dot_d * n_dot_d;
    const float eq_b    = d_dot_d * m_dot_n - n_dot_d * m_dot_d;
    const float eq_c    = d_dot_d * (m_dot_m - Slic3r::sqr(cylinder_radius)) - m_dot_d * m_dot_d;

    const float discr   = eq_b * eq_b - eq_a * eq_c;
    // A negative discriminant corresponds to the infinite line not going through the infinite cylinder.
    if (discr < 0.0f)
        return false;

    // Check if the finite line is going through the finite cylinder.
    const float discr_sqrt = std::sqrt(discr);
    const float t1         = (-eq_b - discr_sqrt) / eq_a;
    if (0.f <= t1 && t1 <= 1.f)
        if (const float cylinder_endcap_t1 = m_dot_d + t1 * n_dot_d; 0.f <= cylinder_endcap_t1 && cylinder_endcap_t1 <= d_dot_d)
            return true;

    const float t2 = (-eq_b + discr_sqrt) / eq_a;
    if (0.f <= t2 && t2 <= 1.f)
        if (const float cylinder_endcap_t2 = (m_dot_d + t2 * n_dot_d); 0.f <= cylinder_endcap_t2 && cylinder_endcap_t2 <= d_dot_d)
            return true;

    return false;
}

// Check if the line is whole inside the capsule, or it is partially inside (intersecting) the capsule.
static bool test_line_inside_capsule(const Vec3f &line_a, const Vec3f &line_b, const Vec3f &capsule_p, const Vec3f &capsule_q, const float capsule_radius) {
    assert(capsule_p != capsule_q);

    // Check if the line intersect any of the spheres forming the capsule.
    if (test_line_inside_sphere(line_a, line_b, capsule_p, capsule_radius) || test_line_inside_sphere(line_a, line_b, capsule_q, capsule_radius))
        return true;

    // Check if the line intersects the cylinder between the centers of the spheres.
    return test_line_inside_cylinder(line_a, line_b, capsule_p, capsule_q, capsule_radius);
}

#ifndef NDEBUG
bool TriangleSelector::verify_triangle_midpoints(const Triangle &tr) const
{
    for (int i = 0; i < 3; ++ i) {
        int v1   = tr.verts_idxs[i];
        int v2   = tr.verts_idxs[next_idx_modulo(i, 3)];
        int vmid = this->triangle_midpoint(tr, v1, v2);
        assert(vmid >= -1);
        if (vmid != -1) {
            Vec3f c1 = 0.5f * (m_vertices[v1].v + m_vertices[v2].v);
            Vec3f c2 = m_vertices[vmid].v;
            float d  = (c2 - c1).norm();
            assert(std::abs(d) < EPSILON);
        }
    }
    return true;
}

bool TriangleSelector::verify_triangle_neighbors(const Triangle &tr, const Vec3i32 &neighbors) const
{
    assert(neighbors(0) >= -1);
    assert(neighbors(1) >= -1);
    assert(neighbors(2) >= -1);
    assert(verify_triangle_midpoints(tr));

    for (int i = 0; i < 3; ++i)
        if (neighbors(i) != -1) {
            const Triangle &tr2 = m_triangles[neighbors(i)];
            assert(verify_triangle_midpoints(tr2));
            int v1 = tr.verts_idxs[i];
            int v2 = tr.verts_idxs[next_idx_modulo(i, 3)];
            assert(tr2.verts_idxs[0] == v1 || tr2.verts_idxs[1] == v1 || tr2.verts_idxs[2] == v1);
            int j = tr2.verts_idxs[0] == v1 ? 0 : tr2.verts_idxs[1] == v1 ? 1 : 2;
            assert(tr2.verts_idxs[j] == v1);
            assert(tr2.verts_idxs[prev_idx_modulo(j, 3)] == v2);
        }
    return true;
}
#endif // NDEBUG

// sides_to_split==-1 : just restore previous split
void TriangleSelector::Triangle::set_division(int sides_to_split, int special_side_idx)
{
    assert(sides_to_split >= 0 && sides_to_split <= 3);
    assert(special_side_idx >= 0 && special_side_idx < 3);
    assert(sides_to_split == 1 || sides_to_split == 2 || special_side_idx == 0);
    this->number_of_splits = char(sides_to_split);
    this->special_side_idx = char(special_side_idx);
}

// Pre-computed barycentric resolver based on Real-Time Collision Detection,
// Ericson, Chapter 3.4.
struct Barycentric
{
public:
    Barycentric(const Vec3f& a, const Vec3f& b, const Vec3f& c) : a_(a)
    {
        const Vec3f v0 = b - a;
        const Vec3f v1 = c - a;
        const float d00 = v0.dot(v0);
        const float d01 = v0.dot(v1);
        const float d11 = v1.dot(v1);
        const float inv_denom = 1.0f / (d00 * d11 - d01 * d01);

        x1_ = (d11 * v0 - d01 * v1) * inv_denom;
        x2_ = (d00 * v1 - d01 * v0) * inv_denom;
    }

    Vec3f calc(const Vec3f& point) const
    {
        const Vec3f v2 = point - a_;
        const float v = v2.dot(x1_);
        const float w = v2.dot(x2_);
        return {1.f - v - w, v, w};
    }

    bool is_point_inside_triangle(const Vec3f& point, float tolerance = 0.f) const
    {
        const Vec3f coordinates = calc(point);
        return std::all_of(begin(coordinates), end(coordinates), [tolerance](float coordinate) {
            return -tolerance <= coordinate && coordinate <= 1.f + tolerance;
        });
    }

    static Vec3f calc(const Vec3f& point, const Vec3f& p1, const Vec3f& p2, const Vec3f& p3)
    {
        const std::array<Vec3f, 3> vectors = {p2 - p1, p3 - p1, point - p1};
        const float d00 = vectors[0].dot(vectors[0]);
        const float d01 = vectors[0].dot(vectors[1]);
        const float d11 = vectors[1].dot(vectors[1]);
        const float d20 = vectors[2].dot(vectors[0]);
        const float d21 = vectors[2].dot(vectors[1]);
        const float denominator = d00 * d11 - d01 * d01;
        const float v = (d11 * d20 - d01 * d21) / denominator;
        const float w = (d00 * d21 - d01 * d20) / denominator;
        return {1.f - v - w, v, w};
    }

private:
    Vec3f a_;
    Vec3f x1_;
    Vec3f x2_;
};

static bool is_point_inside_triangle(const Vec3f &point, const Vec3f &p1, const Vec3f &p2, const Vec3f &p3)
{
    const Vec3f coordinates = Barycentric::calc(point, p1, p2, p3);
    return std::all_of(begin(coordinates), end(coordinates), [](float coordinate) { return 0.f <= coordinate && coordinate <= 1.f; });
}

int TriangleSelector::select_unsplit_triangle(const Vec3f &hit, int facet_idx, const Vec3i32 &neighbors) const
{
    assert(facet_idx < int(m_triangles.size()));
    const Triangle *tr = &m_triangles[facet_idx];
    if (!tr->valid())
        return -1;

    if (!tr->is_split()) {
        if (const std::array<int, 3> &t_vert = m_triangles[facet_idx].verts_idxs; is_point_inside_triangle(hit, m_vertices[t_vert[0]].v, m_vertices[t_vert[1]].v, m_vertices[t_vert[2]].v))
            return facet_idx;

        return -1;
    }

    assert(this->verify_triangle_neighbors(*tr, neighbors));

    int num_of_children = tr->number_of_split_sides() + 1;
    if (num_of_children != 1) {
        for (int i = 0; i < num_of_children; ++i) {
            assert(i < int(tr->children.size()));
            assert(tr->children[i] < int(m_triangles.size()));
            // Recursion, deep first search over the children of this triangle.
            // All children of this triangle were created by splitting a single source triangle of the original mesh.

            const std::array<int, 3> &t_vert = m_triangles[tr->children[i]].verts_idxs;
            if (is_point_inside_triangle(hit, m_vertices[t_vert[0]].v, m_vertices[t_vert[1]].v, m_vertices[t_vert[2]].v))
                return this->select_unsplit_triangle(hit, tr->children[i], this->child_neighbors(*tr, neighbors, i));
        }
    }

    return -1;
}

int TriangleSelector::select_unsplit_triangle(const Vec3f &hit, int facet_idx) const
{
    assert(facet_idx < int(m_triangles.size()));
    if (!m_triangles[facet_idx].valid())
        return -1;

    Vec3i32 neighbors = m_neighbors[facet_idx];
    assert(this->verify_triangle_neighbors(m_triangles[facet_idx], neighbors));
    return this->select_unsplit_triangle(hit, facet_idx, neighbors);
}

void TriangleSelector::select_patch(int facet_start, std::unique_ptr<Cursor> &&cursor, EnforcerBlockerType new_state, const Transform3d& trafo_no_translate, bool triangle_splitting, float highlight_by_angle_deg)
{
    assert(facet_start < m_orig_size_indices);

    // Save current cursor center, squared radius and camera direction, so we don't
    // have to pass it around.
    m_cursor = std::move(cursor);

    // Each cursor decides how finely the triangles it touches are split.
    set_edge_limit(m_cursor->edge_limit());

    const float highlight_angle_limit = -cos(Geometry::deg2rad(highlight_by_angle_deg));

    // BBS
    std::vector<int> start_facets;
    HeightRange* hr_cursor = dynamic_cast<HeightRange*>(m_cursor.get());

    if (hr_cursor) {
        // Orca: the band test of an original facet is independent of every other facet, so it runs in parallel.
        // The facets are then selected serially in ascending order, exactly as a serial loop would.
        const bool           full_depth = hr_cursor->is_full_depth();
        std::vector<uint8_t> inside(m_orig_size_indices, 0);
        tbb::parallel_for(tbb::blocked_range<int>(0, m_orig_size_indices, 4096), [&](const tbb::blocked_range<int> &range) {
            for (int facet_id = range.begin(); facet_id < range.end(); ++facet_id)
                inside[facet_id] = (!full_depth || m_triangles[facet_id].valid()) &&
                                   m_cursor->is_edge_inside_cursor(m_triangles[facet_id], m_vertices);
        });

        // The full depth band visits every facet of the mesh on its own. There is no flood fill that could stop
        // at a boundary and no overhang filter, so inner walls and disconnected internal shells are reached as well.
        if (full_depth) {
            for (int facet_id = 0; facet_id < m_orig_size_indices; ++facet_id)
                if (inside[facet_id])
                    select_triangle(facet_id, new_state, triangle_splitting);
            return;
        }

        for (int facet_id = 0; facet_id < m_orig_size_indices; facet_id++)
            if (inside[facet_id])
                start_facets.push_back(facet_id);
    }
    else {
        start_facets.push_back(facet_start);
    }

    // Keep the visited bitmap between strokes instead of allocating and clearing
    // a mesh-sized bitmap for every sampled mouse position.
    m_brush_visited.resize(m_orig_size_indices, false);
    m_brush_queue.clear();
    Matrix3f normal_matrix = Matrix3f::Identity();
    if (highlight_by_angle_deg != 0.f)
        normal_matrix = trafo_no_translate.linear().inverse().transpose().cast<float>();

    for (int i = 0; i < start_facets.size(); i++) {
        int start_facet_id = start_facets[i];
        if (m_brush_visited[start_facet_id])
            continue;

        // Now start with the facet the pointer points to and check all adjacent facets.
        const size_t first_facet = m_brush_queue.size();
        m_brush_queue.emplace_back(start_facet_id);
        m_brush_visited[start_facet_id] = true;

        // Breadth-first search around the hit point; enqueue each original facet once.
        size_t facet_idx = first_facet;
        while (facet_idx < m_brush_queue.size()) {
            const int facet = m_brush_queue[facet_idx];
            if (highlight_by_angle_deg == 0.f ||
                (normal_matrix * m_face_normals[m_triangles[facet].source_triangle]).normalized().z() < highlight_angle_limit) {
                if (select_triangle(facet, new_state, triangle_splitting)) {
                    // add neighboring facets to list to be processed later
                    for (int neighbor_idx : m_neighbors[facet])
                        if (neighbor_idx >= 0 && !m_brush_visited[neighbor_idx] &&
                            m_cursor->is_facet_visible(neighbor_idx, m_face_normals)) {
                            m_brush_visited[neighbor_idx] = true;
                            m_brush_queue.push_back(neighbor_idx);
                        }
                }
            }
            ++facet_idx;
        }
    }
    for (int facet : m_brush_queue)
        m_brush_visited[facet] = false;
}

bool TriangleSelector::is_facet_clipped(int facet_idx, const ClippingPlane &clp) const
{
    for (int vert_idx : m_triangles[facet_idx].verts_idxs)
        if (clp.is_active() && clp.is_mesh_point_clipped(m_vertices[vert_idx].v))
            return true;

    return false;
}

void TriangleSelector::seed_fill_select_triangles(const Vec3f &hit, int facet_start, const Transform3d& trafo_no_translate,
                                                  const ClippingPlane &clp, float seed_fill_angle, float highlight_by_angle_deg,
                                                  bool force_reselection)
{
    assert(facet_start < m_orig_size_indices);

    // Recompute seed fill only if the cursor is pointing on facet unselected by seed fill or a clipping plane is active.
    if (int start_facet_idx = select_unsplit_triangle(hit, facet_start); start_facet_idx >= 0 && m_triangles[start_facet_idx].is_selected_by_seed_fill() && !force_reselection && !clp.is_active())
        return;

    this->seed_fill_unselect_all_triangles();

    this->begin_visit();
    std::queue<int>   facet_queue;
    facet_queue.push(facet_start);

    const double facet_angle_limit     = cos(Geometry::deg2rad(seed_fill_angle)) - EPSILON;
    const float  highlight_angle_limit = -cos(Geometry::deg2rad(highlight_by_angle_deg));
    Matrix3f     normal_matrix         = Matrix3f::Identity();
    if (highlight_by_angle_deg != 0.f)
        normal_matrix = trafo_no_translate.linear().inverse().transpose().cast<float>();

    // Depth-first traversal of neighbors of the face hit by the ray thrown from the mouse cursor.
    while (!facet_queue.empty()) {
        int current_facet = facet_queue.front();
        facet_queue.pop();

        if (!is_visited(current_facet) &&
            (highlight_by_angle_deg == 0.f ||
             (normal_matrix * m_face_normals[m_triangles[current_facet].source_triangle]).normalized().z() < highlight_angle_limit)) {
            if (m_triangles[current_facet].is_split()) {
                for (int split_triangle_idx = 0; split_triangle_idx <= m_triangles[current_facet].number_of_split_sides(); ++split_triangle_idx) {
                    assert(split_triangle_idx < int(m_triangles[current_facet].children.size()));
                    assert(m_triangles[current_facet].children[split_triangle_idx] < int(m_triangles.size()));
                    if (int child = m_triangles[current_facet].children[split_triangle_idx]; !is_visited(child))
                        // Child triangle shares normal with its parent. Select it.
                        facet_queue.push(child);
                }
            } else {
                select_by_seed_fill(current_facet);
            }

            if (current_facet < m_orig_size_indices)
                // Propagate over the original triangles.
                for (int neighbor_idx : m_neighbors[current_facet]) {
                    assert(neighbor_idx >= -1);
                    if (neighbor_idx >= 0 && !is_visited(neighbor_idx) && !is_facet_clipped(neighbor_idx, clp)) {
                        // Check if neighbour_facet_idx is satisfies angle in seed_fill_angle and append it to facet_queue if it do.
                        const Vec3f &n1 = m_face_normals[m_triangles[neighbor_idx].source_triangle];
                        const Vec3f &n2 = m_face_normals[m_triangles[current_facet].source_triangle];
                        if (std::clamp(n1.dot(n2), 0.f, 1.f) >= facet_angle_limit)
                            facet_queue.push(neighbor_idx);
                    }
                }
        }
        mark_visited(current_facet);
    }
}

void TriangleSelector::precompute_all_neighbors_recursive(const int facet_idx, const Vec3i32 &neighbors, const Vec3i32 &neighbors_propagated, std::vector<Vec3i32> &neighbors_out, std::vector<Vec3i32> &neighbors_propagated_out) const
{
    assert(facet_idx < int(m_triangles.size()));

    const Triangle *tr = &m_triangles[facet_idx];
    if (!tr->valid())
        return;

    neighbors_out[facet_idx]            = neighbors;
    neighbors_propagated_out[facet_idx] = neighbors_propagated;
    if (tr->is_split()) {
        assert(this->verify_triangle_neighbors(*tr, neighbors));

        int num_of_children = tr->number_of_split_sides() + 1;
        if (num_of_children != 1) {
            for (int i = 0; i < num_of_children; ++i) {
                assert(i < int(tr->children.size()));
                assert(tr->children[i] < int(m_triangles.size()));
                // Recursion, deep first search over the children of this triangle.
                // All children of this triangle were created by splitting a single source triangle of the original mesh.
                const Vec3i32 child_neighbors = this->child_neighbors(*tr, neighbors, i);
                this->precompute_all_neighbors_recursive(tr->children[i], child_neighbors,
                                                         this->child_neighbors_propagated(*tr, neighbors_propagated, i, child_neighbors), neighbors_out,
                                                         neighbors_propagated_out);
            }
        }
    }
}

std::pair<std::vector<Vec3i32>, std::vector<Vec3i32>> TriangleSelector::precompute_all_neighbors() const
{
    std::vector<Vec3i32> neighbors(m_triangles.size(), Vec3i32(-1, -1, -1));
    std::vector<Vec3i32> neighbors_propagated(m_triangles.size(), Vec3i32(-1, -1, -1));
    // Orca: the trees are only read, and every original triangle writes just the entries of its own tree.
    tbb::parallel_for(tbb::blocked_range<int>(0, this->m_orig_size_indices, 4096), [&](const tbb::blocked_range<int> &range) {
        for (int facet_idx = range.begin(); facet_idx < range.end(); ++facet_idx) {
            neighbors[facet_idx]            = m_neighbors[facet_idx];
            neighbors_propagated[facet_idx] = neighbors[facet_idx];
            assert(this->verify_triangle_neighbors(m_triangles[facet_idx], neighbors[facet_idx]));
            if (m_triangles[facet_idx].is_split())
                this->precompute_all_neighbors_recursive(facet_idx, neighbors[facet_idx], neighbors_propagated[facet_idx], neighbors, neighbors_propagated);
        }
    });
    return std::make_pair(std::move(neighbors), std::move(neighbors_propagated));
}

const std::pair<std::vector<Vec3i32>, std::vector<Vec3i32>>& TriangleSelector::all_neighbors()
{
    if (m_all_neighbors_revision != m_topology_revision) {
        m_all_neighbors          = this->precompute_all_neighbors();
        m_all_neighbors_revision = m_topology_revision;
    }
    return m_all_neighbors;
}

uint32_t TriangleSelector::begin_visit()
{
    if (m_visit_stamps.size() < m_triangles.size())
        m_visit_stamps.resize(m_triangles.size(), 0);
    if (++m_visit_epoch == 0) {
        // The epoch wrapped around, old stamps could match again.
        std::fill(m_visit_stamps.begin(), m_visit_stamps.end(), 0);
        m_visit_epoch = 1;
    }
    return m_visit_epoch;
}

// It appends all triangles that are touching the edge (vertexi, vertexj) of the triangle.
// It doesn't append the triangles that are touching the triangle only by part of the edge that means the triangles are from lower depth.
void TriangleSelector::append_touching_subtriangles(int itriangle, int vertexi, int vertexj, std::vector<int> &touching_subtriangles_out) const
{
    if (itriangle == -1)
        return;

    auto process_subtriangle = [this, &itriangle, &vertexi, &vertexj, &touching_subtriangles_out](const int subtriangle_idx, Partition partition) -> void {
        assert(subtriangle_idx != -1);
        if (!m_triangles[subtriangle_idx].is_split())
            touching_subtriangles_out.emplace_back(subtriangle_idx);
        else if (int midpoint = this->triangle_midpoint(itriangle, vertexi, vertexj); midpoint != -1)
            append_touching_subtriangles(subtriangle_idx, partition == Partition::First ? vertexi : midpoint, partition == Partition::First ? midpoint : vertexj, touching_subtriangles_out);
        else
            append_touching_subtriangles(subtriangle_idx, vertexi, vertexj, touching_subtriangles_out);
    };

    std::pair<int, int> touching = this->triangle_subtriangles(itriangle, vertexi, vertexj);
    if (touching.first != -1)
        process_subtriangle(touching.first, Partition::First);

    if (touching.second != -1)
        process_subtriangle(touching.second, Partition::Second);
}

// It appends all edges that are touching the edge (vertexi, vertexj) of the triangle and are not selected by seed fill
// It doesn't append the edges that are touching the triangle only by part of the edge that means the triangles are from lower depth.
void TriangleSelector::append_touching_edges(int itriangle, int vertexi, int vertexj, std::vector<Vec2i32> &touching_edges_out) const
{
    if (itriangle == -1)
        return;

    auto process_subtriangle = [this, &itriangle, &vertexi, &vertexj, &touching_edges_out](const int subtriangle_idx, Partition partition) -> void {
        assert(subtriangle_idx != -1);
        if (!m_triangles[subtriangle_idx].is_split()) {
            if (!m_triangles[subtriangle_idx].is_selected_by_seed_fill()) {
                int midpoint = this->triangle_midpoint(itriangle, vertexi, vertexj);
                if (partition == Partition::First && midpoint != -1) {
                    touching_edges_out.emplace_back(vertexi, midpoint);
                } else if (partition == Partition::First && midpoint == -1) {
                    touching_edges_out.emplace_back(vertexi, vertexj);
                } else {
                    assert(midpoint != -1 && partition == Partition::Second);
                    touching_edges_out.emplace_back(midpoint, vertexj);
                }
            }
        } else if (int midpoint = this->triangle_midpoint(itriangle, vertexi, vertexj); midpoint != -1)
            append_touching_edges(subtriangle_idx, partition == Partition::First ? vertexi : midpoint, partition == Partition::First ? midpoint : vertexj,
                                  touching_edges_out);
        else
            append_touching_edges(subtriangle_idx, vertexi, vertexj, touching_edges_out);
    };

    std::pair<int, int> touching = this->triangle_subtriangles(itriangle, vertexi, vertexj);
    if (touching.first != -1)
        process_subtriangle(touching.first, Partition::First);

    if (touching.second != -1)
        process_subtriangle(touching.second, Partition::Second);
}

std::vector<int> TriangleSelector::get_touching_leaf_triangles(int facet_idx, const Vec3i32 &neighbors, const Vec3i32 &neighbors_propagated) const
{
    std::vector<int> touching_triangles;
    this->get_touching_leaf_triangles(facet_idx, neighbors, neighbors_propagated, touching_triangles);
    return touching_triangles;
}

void TriangleSelector::get_touching_leaf_triangles(int facet_idx, const Vec3i32 &neighbors, const Vec3i32 &neighbors_propagated, std::vector<int> &touching_triangles) const
{
    assert(facet_idx != -1 && facet_idx < int(m_triangles.size()));
    assert(this->verify_triangle_neighbors(m_triangles[facet_idx], neighbors));
    touching_triangles.clear();
    Vec3i32          vertices = {m_triangles[facet_idx].verts_idxs[0], m_triangles[facet_idx].verts_idxs[1], m_triangles[facet_idx].verts_idxs[2]};
    append_touching_subtriangles(neighbors(0), vertices(1), vertices(0), touching_triangles);
    append_touching_subtriangles(neighbors(1), vertices(2), vertices(1), touching_triangles);
    append_touching_subtriangles(neighbors(2), vertices(0), vertices(2), touching_triangles);

    for (int neighbor_idx : neighbors_propagated)
        if (neighbor_idx != -1 && !m_triangles[neighbor_idx].is_split())
            touching_triangles.emplace_back(neighbor_idx);
}

namespace {
// Which leaf triangles touch each other. Every row is sorted and free of duplicates. Stored in a single array, as
// a vector per triangle is slow to allocate and to walk on large meshes.
class LeafAdjacency
{
public:
    struct Row
    {
        const int *first;
        const int *last;
        const int *begin() const { return first; }
        const int *end() const { return last; }
    };

    // touching(leaf, out) replaces the content of out with the leaves touching the given one. Called from many threads.
    template<typename Touching> void build(size_t triangles_count, const std::vector<int> &leaves, const Touching &touching)
    {
        constexpr size_t chunk_size = 8192;
        std::vector<std::vector<std::pair<int, int>>> pairs((leaves.size() + chunk_size - 1) / chunk_size);
        std::vector<std::atomic<uint32_t>>            cursor(triangles_count);
        tbb::parallel_for(size_t(0), pairs.size(), [&](size_t chunk) {
            std::vector<int> found;
            const size_t     last = std::min(leaves.size(), (chunk + 1) * chunk_size);
            pairs[chunk].reserve(4 * chunk_size);
            for (size_t i = chunk * chunk_size; i < last; ++i) {
                touching(leaves[i], found);
                for (int other : found) {
                    pairs[chunk].emplace_back(leaves[i], other);
                    cursor[leaves[i]].fetch_add(1, std::memory_order_relaxed);
                    cursor[other].fetch_add(1, std::memory_order_relaxed);
                }
            }
        });

        m_begin.resize(triangles_count);
        m_end.resize(triangles_count);
        uint32_t total = 0;
        for (size_t i = 0; i < triangles_count; ++i) {
            m_begin[i] = total;
            total += cursor[i].load(std::memory_order_relaxed);
            cursor[i].store(m_begin[i], std::memory_order_relaxed);
            m_end[i] = total;
        }

        // Touching is mutual, but it is only found from one side where the triangles are split differently.
        m_items.resize(total);
        tbb::parallel_for(size_t(0), pairs.size(), [&](size_t chunk) {
            for (const auto &[a, b] : pairs[chunk]) {
                m_items[cursor[a].fetch_add(1, std::memory_order_relaxed)] = b;
                m_items[cursor[b].fetch_add(1, std::memory_order_relaxed)] = a;
            }
        });
        tbb::parallel_for(tbb::blocked_range<size_t>(0, triangles_count, chunk_size), [&](const tbb::blocked_range<size_t> &range) {
            for (size_t i = range.begin(); i < range.end(); ++i) {
                const auto first = m_items.begin() + m_begin[i];
                const auto last  = m_items.begin() + m_end[i];
                std::sort(first, last);
                m_end[i] = uint32_t(std::unique(first, last) - m_items.begin());
            }
        });
    }

    // For data kept alongside the rows: the number of slots, and the slot of an entry of a row.
    size_t slots_count() const { return m_items.size(); }
    size_t slot(const int *entry) const { return size_t(entry - m_items.data()); }

    Row operator[](int tr_idx) const { return {m_items.data() + m_begin[tr_idx], m_items.data() + m_end[tr_idx]}; }

private:
    std::vector<uint32_t> m_begin;
    std::vector<uint32_t> m_end;
    std::vector<int>      m_items;
};
} // namespace

int TriangleSelector::remove_small_regions(float max_area, float max_width, float blend_radius, const Transform3d &trafo, int line_state)
{
    if (max_area <= 0.f && max_width <= 0.f)
        return 0;
    blend_radius = std::max(blend_radius, 1e-3f);

    const Matrix3f linear = trafo.linear().cast<float>();
    const auto     corner = [this](int tr_idx, int i) -> const Vec3f & { return m_vertices[m_triangles[tr_idx].verts_idxs[i]].v; };
    const auto     leaf_area = [&](int tr_idx) {
        const Vec3f a = linear * corner(tr_idx, 0);
        const Vec3f b = linear * corner(tr_idx, 1);
        const Vec3f c = linear * corner(tr_idx, 2);
        return 0.5f * (b - a).cross(c - a).norm();
    };
    const auto leaf_centroid = [&](int tr_idx) -> Vec3f {
        return linear * ((corner(tr_idx, 0) + corner(tr_idx, 1) + corner(tr_idx, 2)) / 3.f);
    };

    struct Region
    {
        std::vector<int>    triangles;
        float               area = 0.f;
        EnforcerBlockerType state = EnforcerBlockerType::NONE;
    };

    // The leaves and their neighbors only change when repainted triangles are merged.
    std::vector<int> leaves;
    LeafAdjacency    adjacency;
    const auto       build_graph = [&]() {
        const std::vector<Vec3i32> &neighbors            = this->all_neighbors().first;
        const std::vector<Vec3i32> &neighbors_propagated = this->all_neighbors().second;
        leaves.clear();
        for (int tr_idx = 0; tr_idx < int(m_triangles.size()); ++tr_idx)
            if (m_triangles[tr_idx].valid() && !m_triangles[tr_idx].is_split())
                leaves.push_back(tr_idx);
        adjacency.build(m_triangles.size(), leaves, [&](int tr_idx, std::vector<int> &out) {
            this->get_touching_leaf_triangles(tr_idx, neighbors[tr_idx], neighbors_propagated[tr_idx], out);
            out.erase(std::remove_if(out.begin(), out.end(), [&](int touching) {
                return touching < 0 || touching == tr_idx || !m_triangles[touching].valid() || m_triangles[touching].is_split();
            }), out.end());
        });
    };

    int      repainted_total = 0;
    uint64_t graph_revision  = 0;
    // A repainted speck can join a neighboring region and form a bigger one, so go on until nothing changes.
    for (int pass = 0; pass < 8; ++pass) {
        if (pass == 0 || graph_revision != m_topology_revision) {
            build_graph();
            graph_revision = m_topology_revision;
        }

        // Connected regions of one state.
        std::vector<int>    region_of(m_triangles.size(), -1);
        std::vector<Region> regions;
        for (int seed : leaves) {
            if (region_of[seed] != -1)
                continue;
            const int region_idx = int(regions.size());
            regions.emplace_back();
            Region &region = regions.back();
            region.state   = m_triangles[seed].get_state();
            std::queue<int> queue;
            queue.push(seed);
            region_of[seed] = region_idx;
            while (!queue.empty()) {
                const int current = queue.front();
                queue.pop();
                region.triangles.push_back(current);
                region.area += leaf_area(current);
                for (int next : adjacency[current])
                    if (region_of[next] == -1 && m_triangles[next].get_state() == region.state) {
                        region_of[next] = region_idx;
                        queue.push(next);
                    }
            }
        }

        // The pieces to repaint: whole regions up to max_area, and the thin parts of the other regions.
        struct Piece
        {
            std::vector<int> triangles;
            float            area   = 0.f;
            int              region = -1;
        };
        std::vector<Piece> pieces;
        std::vector<int>   piece_of(m_triangles.size(), -1);
        for (int region_idx = 0; region_idx < int(regions.size()); ++region_idx)
            if (regions[region_idx].area <= max_area) {
                for (int tr_idx : regions[region_idx].triangles)
                    piece_of[tr_idx] = int(pieces.size());
                pieces.push_back({regions[region_idx].triangles, regions[region_idx].area, region_idx});
            }

        // Thin lines and dashes: parts of a region narrower than max_width, whatever their area. The depth of a triangle
        // is its distance from the border of its region, walking inside the region. Triangles at least half the width
        // deep form the core of the region, and everything within max_width of the core is kept (twice the depth, as the
        // walk over triangle centers overestimates distances and must not shave the borders of wide regions). What is
        // left are strips with no core, or tabs sticking out of a core, both narrower than max_width. Done in the first
        // pass only, as the borders move once a strip is gone and the regions would erode further pass after pass.
        if (pass == 0 && max_width > 0.f) {
            constexpr float  unreached = std::numeric_limits<float>::max();
            std::vector<Vec3f> centroid(m_triangles.size(), Vec3f::Zero());
            for (int tr_idx : leaves)
                centroid[tr_idx] = leaf_centroid(tr_idx);

            using QueueItem = std::pair<float, int>;
            // Walks the surface from the triangles with a source point, inside their region, up to the limit. Every
            // triangle reached takes the nearest source point of its neighbors and the straight distance to it: a sum
            // of steps between triangle centers zigzags and would make strips look a third wider than they are.
            const auto spread = [&](std::vector<float> &distance, std::vector<Vec3f> &source, float limit) {
                std::priority_queue<QueueItem, std::vector<QueueItem>, std::greater<QueueItem>> queue;
                for (int tr_idx : leaves)
                    if (distance[tr_idx] < unreached)
                        queue.emplace(distance[tr_idx], tr_idx);
                while (!queue.empty()) {
                    const auto [dist, current] = queue.top();
                    queue.pop();
                    if (dist > distance[current])
                        continue;
                    for (int next : adjacency[current]) {
                        if (region_of[next] != region_of[current])
                            continue;
                        const float next_dist = (centroid[next] - source[current]).norm();
                        if (next_dist <= limit && next_dist < distance[next]) {
                            distance[next] = next_dist;
                            source[next]   = source[current];
                            queue.emplace(next_dist, next);
                        }
                    }
                }
            };

            // The border of a triangle is taken halfway to the center of its neighbor of another region.
            const float        half_width = 0.5f * max_width;
            std::vector<float> depth(m_triangles.size(), unreached);
            std::vector<Vec3f> source(m_triangles.size(), Vec3f::Zero());
            for (int tr_idx : leaves)
                for (int next : adjacency[tr_idx])
                    if (region_of[next] != region_of[tr_idx]) {
                        const Vec3f border = 0.5f * (centroid[next] + centroid[tr_idx]);
                        const float dist   = (border - centroid[tr_idx]).norm();
                        if (dist < depth[tr_idx]) {
                            depth[tr_idx]  = dist;
                            source[tr_idx] = border;
                        }
                    }
            // Nothing deeper than half_width matters, so the walk can stop there.
            spread(depth, source, half_width);

            std::vector<float> from_core(m_triangles.size(), unreached);
            for (int tr_idx : leaves)
                if (depth[tr_idx] >= half_width) {
                    from_core[tr_idx] = 0.f;
                    source[tr_idx]    = centroid[tr_idx];
                }
            spread(from_core, source, max_width);

            for (int seed : leaves) {
                if (piece_of[seed] != -1 || from_core[seed] < unreached ||
                    (line_state >= 0 && int(m_triangles[seed].get_state()) != line_state))
                    continue;
                const int piece_idx = int(pieces.size());
                pieces.push_back({{}, 0.f, region_of[seed]});
                std::queue<int> queue;
                queue.push(seed);
                piece_of[seed] = piece_idx;
                while (!queue.empty()) {
                    const int current = queue.front();
                    queue.pop();
                    pieces[piece_idx].triangles.push_back(current);
                    pieces[piece_idx].area += leaf_area(current);
                    for (int next : adjacency[current])
                        if (piece_of[next] == -1 && region_of[next] == region_of[seed] && from_core[next] == unreached) {
                            piece_of[next] = piece_idx;
                            queue.push(next);
                        }
                }
            }
        }

        std::vector<int> specks(pieces.size());
        std::iota(specks.begin(), specks.end(), 0);
        std::sort(specks.begin(), specks.end(), [&pieces](int l, int r) { return pieces[l].area < pieces[r].area; });

        int repainted = 0;
        for (int piece_idx : specks) {
            const Piece  &piece  = pieces[piece_idx];
            const Region &region = regions[piece.region];

            // A neighbor repainted into this very state earlier in the pass makes this part of a bigger region, which
            // may be above the limit. Leave the decision to the next pass. A thin piece does not get any wider from a
            // speck that joined it, and it is only found in the first pass, so it goes anyway.
            const bool is_thin = piece.region >= 0 && regions[piece.region].area > max_area;
            bool joined_another_region = false;
            for (int tr_idx : piece.triangles) {
                if (is_thin)
                    break;
                for (int next : adjacency[tr_idx])
                    if (region_of[next] != piece.region && m_triangles[next].get_state() == region.state) {
                        joined_another_region = true;
                        break;
                    }
                if (joined_another_region)
                    break;
            }
            if (joined_another_region)
                continue;

            if (is_thin) {
                // A line is filled by the colors along its sides, each growing into it up to the middle, so a line between
                // white and blue is split between them. A vote over the surface around it would hand the whole line to
                // whatever color covers most of the area nearby, a face or a hand next to a collar for example.
                std::unordered_map<int, float>               distance;
                std::unordered_map<int, std::pair<Vec3f, int>> nearest; // border point and the state found there
                using QueueItem = std::pair<float, int>;
                std::priority_queue<QueueItem, std::vector<QueueItem>, std::greater<QueueItem>> queue;
                for (int tr_idx : piece.triangles) {
                    const Vec3f center = leaf_centroid(tr_idx);
                    for (int next : adjacency[tr_idx]) {
                        const EnforcerBlockerType state = m_triangles[next].get_state();
                        if (piece_of[next] == piece_idx || state == region.state)
                            continue;
                        const Vec3f border = 0.5f * (center + leaf_centroid(next));
                        const float dist   = (border - center).norm();
                        auto        found  = distance.find(tr_idx);
                        if (found == distance.end() || dist < found->second) {
                            distance[tr_idx] = dist;
                            nearest[tr_idx]  = {border, int(state)};
                        }
                    }
                    if (auto found = distance.find(tr_idx); found != distance.end())
                        queue.emplace(found->second, tr_idx);
                }
                while (!queue.empty()) {
                    const auto [dist, current] = queue.top();
                    queue.pop();
                    if (dist > distance[current])
                        continue;
                    for (int next : adjacency[current]) {
                        if (piece_of[next] != piece_idx)
                            continue;
                        const float next_dist = (leaf_centroid(next) - nearest[current].first).norm();
                        auto        found     = distance.find(next);
                        if (found == distance.end() || next_dist < found->second) {
                            distance[next] = next_dist;
                            nearest[next]  = nearest[current];
                            queue.emplace(next_dist, next);
                        }
                    }
                }
                if (nearest.empty())
                    continue;
                for (const auto &[tr_idx, found] : nearest)
                    m_triangles[tr_idx].set_state(EnforcerBlockerType(found.second));
                ++repainted;
                continue;
            }

            // Walk the surface outwards from the speck in every direction (Dijkstra over triangle centers, so the walk
            // follows the mesh and never leaks through a thin wall) and let every triangle of another state vote for its
            // state with its area, weighted down linearly with the distance. The walk is bounded by the blend radius,
            // but the triangles right at the speck always vote, however large they are.
            std::unordered_map<int, float> distance;
            using QueueItem = std::pair<float, int>;
            std::priority_queue<QueueItem, std::vector<QueueItem>, std::greater<QueueItem>> queue;
            for (int tr_idx : piece.triangles) {
                distance[tr_idx] = 0.f;
                queue.emplace(0.f, tr_idx);
            }
            std::map<int, float> votes;
            while (!queue.empty()) {
                const auto [dist, current] = queue.top();
                queue.pop();
                if (dist > distance[current])
                    continue;
                const bool in_piece = piece_of[current] == piece_idx;
                if (!in_piece && m_triangles[current].get_state() != region.state) {
                    const float falloff = std::max(0.05f, 1.f - dist / blend_radius);
                    votes[int(m_triangles[current].get_state())] += leaf_area(current) * falloff;
                }
                const Vec3f center = leaf_centroid(current);
                for (int next : adjacency[current]) {
                    if (piece_of[next] == piece_idx)
                        continue;
                    const float next_dist = dist + (leaf_centroid(next) - center).norm();
                    // Direct neighbors are accepted at any distance, the rest only within the radius.
                    if (next_dist > blend_radius && !in_piece)
                        continue;
                    auto found = distance.find(next);
                    if (found == distance.end() || next_dist < found->second) {
                        distance[next] = next_dist;
                        queue.emplace(next_dist, next);
                    }
                }
            }
            if (votes.empty())
                continue;

            const auto winner = std::max_element(votes.begin(), votes.end(), [](const auto &l, const auto &r) { return l.second < r.second; });
            for (int tr_idx : piece.triangles)
                m_triangles[tr_idx].set_state(EnforcerBlockerType(winner->first));
            ++repainted;
        }

        if (repainted == 0)
            break;
        repainted_total += repainted;

        for (Triangle &triangle : m_triangles)
            if (triangle.is_split() && triangle.valid())
                remove_useless_children(int(&triangle - &m_triangles.front()));
    }

    return repainted_total;
}

namespace {
// The part of segment p0-p1 covered by the collinear segment q0-q1. False if they do not overlap.
bool collinear_overlap_segment(const Vec3f &p0, const Vec3f &p1, const Vec3f &q0, const Vec3f &q1, Vec3f &from, Vec3f &to)
{
    constexpr float tolerance = 1e-3f;
    const Vec3f     d         = p1 - p0;
    const float     length    = d.norm();
    if (length < 1e-6f)
        return false;

    const Vec3f dir = d / length;
    for (const Vec3f *q : {&q0, &q1}) {
        const Vec3f rel = *q - p0;
        if ((rel - dir * rel.dot(dir)).norm() > tolerance)
            return false;
    }

    const float t0 = (q0 - p0).dot(dir);
    const float t1 = (q1 - p0).dot(dir);
    const float lo = std::max(0.f, std::min(t0, t1));
    const float hi = std::min(length, std::max(t0, t1));
    if (hi - lo < 1e-5f)
        return false;
    from = p0 + dir * lo;
    to   = p0 + dir * hi;
    return true;
}

// Points in space with an "is any of them within this distance of" query. A uniform hash grid.
class PointGrid
{
public:
    explicit PointGrid(float cell_size) : m_cell(cell_size) {}

    void insert(const Vec3f &point)
    {
        m_cells[key(index(point.x()), index(point.y()), index(point.z()))].push_back(point);
        ++m_count;
    }
    bool empty() const { return m_count == 0; }

    bool any_within(const Vec3f &center, float distance) const
    {
        const float distance_sqr = distance * distance;
        const int   lo[3]        = {index(center.x() - distance), index(center.y() - distance), index(center.z() - distance)};
        const int   hi[3]        = {index(center.x() + distance), index(center.y() + distance), index(center.z() + distance)};
        const double span        = double(hi[0] - lo[0] + 1) * double(hi[1] - lo[1] + 1) * double(hi[2] - lo[2] + 1);

        const auto close_in = [&](const std::vector<Vec3f> &points) {
            for (const Vec3f &point : points)
                if ((point - center).squaredNorm() <= distance_sqr)
                    return true;
            return false;
        };

        if (span > double(m_cells.size())) {
            // A big query box (a long triangle): cheaper to look at every occupied cell than at every cell of the box.
            for (const auto &cell : m_cells)
                if (close_in(cell.second))
                    return true;
            return false;
        }
        for (int x = lo[0]; x <= hi[0]; ++x)
            for (int y = lo[1]; y <= hi[1]; ++y)
                for (int z = lo[2]; z <= hi[2]; ++z)
                    if (auto cell = m_cells.find(key(x, y, z)); cell != m_cells.end() && close_in(cell->second))
                        return true;
        return false;
    }

private:
    int index(float coordinate) const { return int(std::floor(coordinate / m_cell)); }
    static uint64_t key(int x, int y, int z)
    {
        constexpr int      offset = 1 << 20;
        constexpr uint64_t mask   = (uint64_t(1) << 21) - 1;
        return (uint64_t(x + offset) & mask) | ((uint64_t(y + offset) & mask) << 21) | ((uint64_t(z + offset) & mask) << 42);
    }

    float                                            m_cell;
    size_t                                           m_count = 0;
    std::unordered_map<uint64_t, std::vector<Vec3f>> m_cells;
};
} // namespace

bool TriangleSelector::paint_visible_facets(EnforcerBlockerType state, const std::vector<EnforcerBlockerType>& filter,
                                            const Transform3d& transform,
                                            const std::function<bool(const std::array<Vec3f, 3>&)>& crosses_boundary,
                                            const std::function<bool(const Vec3f&, int)>& contains)
{
    struct SavedCursor
    {
        TriangleSelector& selector;
        std::unique_ptr<Cursor> cursor;
        float edge_limit_sqr;
        ~SavedCursor()
        {
            selector.m_cursor = std::move(cursor);
            selector.m_edge_limit_sqr = edge_limit_sqr;
        }
    } saved{*this, std::move(m_cursor), m_edge_limit_sqr};
    m_cursor = std::make_unique<Sphere>(Vec3f::Zero(), Vec3f::Zero(), 1.f, transform, ClippingPlane());
    set_edge_limit(.1f * m_cursor->radius);

    const auto paint = [&](const auto& self, int index, const Vec3i32& neighbors, int depth) -> bool {
        const bool was_split = m_triangles[index].is_split();
        if (!was_split) {
            Triangle& triangle = m_triangles[index];
            const auto old_state = triangle.get_state();
            if (old_state == state || (!filter.empty() && std::find(filter.begin(), filter.end(), old_state) == filter.end()))
                return false;

            const auto& vertices = triangle.verts_idxs;
            const std::array<Vec3f, 3> corners{m_vertices[vertices[0]].v, m_vertices[vertices[1]].v, m_vertices[vertices[2]].v};
            if (depth < 14 && crosses_boundary(corners))
                split_triangle(index, neighbors);
            if (!m_triangles[index].is_split()) {
                const Vec3f center = (corners[0] + corners[1] + corners[2]) / 3.f;
                if (!contains(center, m_triangles[index].source_triangle))
                    return false;
                m_triangles[index].set_state(state);
                return true;
            }
        }

        bool changed = false;
        const int count = m_triangles[index].number_of_split_sides() + 1;
        for (int i = 0; i < count; ++i) {
            const Triangle& triangle = m_triangles[index];
            changed |= self(self, triangle.children[i], child_neighbors(triangle, neighbors, i), depth + 1);
        }
        if (!changed && !was_split)
            undivide_triangle(index);
        return changed;
    };

    bool changed = false;
    for (int i = 0; i < m_orig_size_indices; ++i)
        changed |= paint(paint, i, m_neighbors[i], 0);
    return changed;
}

void TriangleSelector::refine_triangle_recursive(int facet_idx, const Vec3i32 &neighbors, const std::function<bool(int)> &should_split)
{
    if (!m_triangles[facet_idx].valid())
        return;

    if (!m_triangles[facet_idx].is_split()) {
        if (!should_split(facet_idx))
            return;
        this->split_triangle(facet_idx, neighbors);
        if (!m_triangles[facet_idx].is_split())
            return;
    }

    // Triangles may have been reallocated by the split, so always go through the index.
    const int num_of_children = m_triangles[facet_idx].number_of_split_sides() + 1;
    if (num_of_children == 1)
        return;
    for (int i = 0; i < num_of_children; ++i) {
        const Triangle &tr = m_triangles[facet_idx];
        this->refine_triangle_recursive(tr.children[i], this->child_neighbors(tr, neighbors, i), should_split);
    }
}

int TriangleSelector::smooth_boundaries(float radius, const Transform3d &trafo)
{
    radius = std::max(radius, 0.05f);
    // Edge length of the triangles in the refined strip along a border. Smaller is smoother and costs more triangles.
    const float step = std::max(radius * 0.25f, 0.05f);
    // Safety net for pathological input: stop refining beyond this many triangles.
    constexpr size_t max_triangles = 4000000;

    const Matrix3f linear = trafo.linear().cast<float>();
    const auto     corner = [this](int tr_idx, int i) -> const Vec3f & { return m_vertices[m_triangles[tr_idx].verts_idxs[i]].v; };
    const auto     world_corner = [&](int tr_idx, int i) -> Vec3f { return linear * corner(tr_idx, i); };

    // split_triangle() consults the cursor for how to measure edges and for the edge limit, so leave a plain one in place
    // while refining, and put everything back the way it was found.
    struct SavedCursorState
    {
        TriangleSelector       &selector;
        std::unique_ptr<Cursor> cursor;
        float                   edge_limit_sqr;
        ~SavedCursorState()
        {
            selector.m_cursor         = std::move(cursor);
            selector.m_edge_limit_sqr = edge_limit_sqr;
        }
    } saved{*this, std::move(m_cursor), m_edge_limit_sqr};
    m_cursor = std::make_unique<Sphere>(Vec3f::Zero(), Vec3f::Zero(), 1.f, trafo, ClippingPlane());
    // For a uniformly scaled object the edges are measured in mesh coordinates, and the radius of a cursor of world
    // radius 1 is exactly the factor from world to mesh length. Otherwise edges are measured in world coordinates.
    this->set_edge_limit(step * m_cursor->radius);

    // The graph of touching unsplit triangles.
    std::vector<int> leaves;
    LeafAdjacency    adjacency;
    const auto       build_graph = [&]() {
        const auto  all_neighbors        = this->precompute_all_neighbors();
        const auto &neighbors            = all_neighbors.first;
        const auto &neighbors_propagated = all_neighbors.second;
        leaves.clear();
        for (int tr_idx = 0; tr_idx < int(m_triangles.size()); ++tr_idx)
            if (m_triangles[tr_idx].valid() && !m_triangles[tr_idx].is_split())
                leaves.push_back(tr_idx);
        adjacency.build(m_triangles.size(), leaves, [&](int tr_idx, std::vector<int> &out) {
            this->get_touching_leaf_triangles(tr_idx, neighbors[tr_idx], neighbors_propagated[tr_idx], out);
            out.erase(std::remove_if(out.begin(), out.end(), [&](int touching) {
                return touching < 0 || touching == tr_idx || !m_triangles[touching].valid() || m_triangles[touching].is_split();
            }), out.end());
        });
    };

    // Sample the borders between different states. The refinement and the vote are both driven by the distance to them.
    PointGrid borders(std::max(radius, step));
    build_graph();
    for (int tr_a : leaves)
        for (int tr_b : adjacency[tr_a]) {
            if (tr_b < tr_a || m_triangles[tr_a].get_state() == m_triangles[tr_b].get_state())
                continue;
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j) {
                    Vec3f from, to;
                    if (!collinear_overlap_segment(corner(tr_a, i), corner(tr_a, (i + 1) % 3), corner(tr_b, j), corner(tr_b, (j + 1) % 3), from, to))
                        continue;
                    from = linear * from;
                    to   = linear * to;
                    const int pieces = std::max(1, int(std::ceil((to - from).norm() / step)));
                    for (int k = 0; k <= pieces; ++k)
                        borders.insert(from + (to - from) * (float(k) / float(pieces)));
                }
        }
    if (borders.empty())
        return 0;

    // Split the triangles near a border into small ones. Triangles are tested as a bounding sphere, which errs on the side
    // of splitting a little more than needed, and the children are then tested more tightly.
    const float step_sqr     = step * step;
    const auto  should_split = [&](int tr_idx) {
        if (m_triangles.size() > max_triangles)
            return false;
        const std::array<Vec3f, 3> pts = {world_corner(tr_idx, 0), world_corner(tr_idx, 1), world_corner(tr_idx, 2)};
        const float longest_sqr = std::max({(pts[1] - pts[0]).squaredNorm(), (pts[2] - pts[1]).squaredNorm(), (pts[0] - pts[2]).squaredNorm()});
        if (longest_sqr <= step_sqr)
            return false;
        const Vec3f center = (pts[0] + pts[1] + pts[2]) / 3.f;
        const float spread = std::sqrt(std::max({(pts[0] - center).squaredNorm(), (pts[1] - center).squaredNorm(), (pts[2] - center).squaredNorm()}));
        return borders.any_within(center, radius + spread);
    };
    const std::function<bool(int)> should_split_fn = should_split;
    // Most of the mesh is nowhere near a border, so sort that part out in parallel first.
    std::vector<char> refine(m_orig_size_indices, 0);
    tbb::parallel_for(tbb::blocked_range<int>(0, m_orig_size_indices, 1024), [&](const tbb::blocked_range<int> &range) {
        for (int tr_idx = range.begin(); tr_idx < range.end(); ++tr_idx)
            refine[tr_idx] = m_triangles[tr_idx].is_split() || should_split(tr_idx);
    });
    for (int tr_idx = 0; tr_idx < m_orig_size_indices; ++tr_idx)
        if (refine[tr_idx])
            this->refine_triangle_recursive(tr_idx, m_neighbors[tr_idx], should_split_fn);

    // The triangles that may change: the ones within the radius of a border.
    build_graph();
    std::vector<Vec3f> centers(m_triangles.size(), Vec3f::Zero());
    std::vector<float> areas(m_triangles.size(), 0.f);
    for (int tr_idx : leaves) {
        const std::array<Vec3f, 3> pts = {world_corner(tr_idx, 0), world_corner(tr_idx, 1), world_corner(tr_idx, 2)};
        centers[tr_idx] = (pts[0] + pts[1] + pts[2]) / 3.f;
        areas[tr_idx]   = 0.5f * (pts[1] - pts[0]).cross(pts[2] - pts[0]).norm();
    }
    std::vector<char> in_band(leaves.size(), 0);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, leaves.size(), 1024), [&](const tbb::blocked_range<size_t> &range) {
        for (size_t i = range.begin(); i < range.end(); ++i)
            in_band[i] = borders.any_within(centers[leaves[i]], radius);
    });
    std::vector<int> band;
    for (size_t i = 0; i < leaves.size(); ++i)
        if (in_band[i])
            band.push_back(leaves[i]);

    // What the vote below reads over and over, packed together.
    struct Voter
    {
        float area  = 0.f;
        int   state = 0;
    };
    std::vector<Voter> voters(m_triangles.size());
    std::vector<float> steps(adjacency.slots_count());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, leaves.size(), 4096), [&](const tbb::blocked_range<size_t> &range) {
        for (size_t i = range.begin(); i < range.end(); ++i) {
            const int tr_idx = leaves[i];
            voters[tr_idx]   = {areas[tr_idx], int(m_triangles[tr_idx].get_state())};
            for (const int &next : adjacency[tr_idx])
                steps[adjacency.slot(&next)] = (centers[next] - centers[tr_idx]).norm();
        }
    });

    // Every triangle of the band takes the state that wins the weighted vote of the surface around it. All votes are
    // counted on the states as they were, and applied only afterwards.
    struct Walk
    {
        std::vector<float> distance;
        std::vector<int>   touched;
    };
    tbb::enumerable_thread_specific<Walk> walks([this] { return Walk{std::vector<float>(m_triangles.size(), FLT_MAX), {}}; });
    std::vector<EnforcerBlockerType>      new_states(band.size());
    const auto vote = [&](size_t band_idx, std::vector<float> &distance, std::vector<int> &touched) {
        const int origin = band[band_idx];

        using QueueItem = std::pair<float, int>;
        std::priority_queue<QueueItem, std::vector<QueueItem>, std::greater<QueueItem>> queue;
        std::vector<std::pair<int, float>>                                              votes;
        distance[origin] = 0.f;
        touched.push_back(origin);
        queue.emplace(0.f, origin);
        while (!queue.empty()) {
            const auto [dist, current] = queue.top();
            queue.pop();
            if (dist > distance[current])
                continue;

            // Gaussian falloff, down to about 13% of the weight at the edge of the radius.
            const float weight = voters[current].area * std::exp(-2.f * (dist / radius) * (dist / radius));
            const int   state  = voters[current].state;
            if (auto vote = std::find_if(votes.begin(), votes.end(), [state](const auto &v) { return v.first == state; }); vote != votes.end())
                vote->second += weight;
            else
                votes.emplace_back(state, weight);

            for (const int &next : adjacency[current]) {
                const float next_dist = dist + steps[adjacency.slot(&next)];
                if (next_dist <= radius && next_dist < distance[next]) {
                    if (distance[next] == FLT_MAX)
                        touched.push_back(next);
                    distance[next] = next_dist;
                    queue.emplace(next_dist, next);
                }
            }
        }
        for (int tr_idx : touched)
            distance[tr_idx] = FLT_MAX;
        touched.clear();

        // Keep the current state unless another one clearly wins, so equal votes do not make the borders flicker.
        const EnforcerBlockerType current_state = m_triangles[origin].get_state();
        float                     current_vote  = 0.f;
        for (const auto &vote : votes)
            if (vote.first == int(current_state))
                current_vote = vote.second;
        new_states[band_idx] = current_state;
        float best_vote      = current_vote * 1.0001f + 1e-9f;
        for (const auto &vote : votes)
            if (vote.second > best_vote) {
                best_vote            = vote.second;
                new_states[band_idx] = EnforcerBlockerType(vote.first);
            }
    };
    // Every thread needs a distance for each triangle of the mesh, so do not use too many of them.
    tbb::task_arena arena(std::min(tbb::this_task_arena::max_concurrency(), 8));
    arena.execute([&] {
        tbb::parallel_for(tbb::blocked_range<size_t>(0, band.size(), 256), [&](const tbb::blocked_range<size_t> &range) {
            Walk &walk = walks.local();
            for (size_t band_idx = range.begin(); band_idx < range.end(); ++band_idx)
                vote(band_idx, walk.distance, walk.touched);
        });
    });

    int changed = 0;
    for (size_t band_idx = 0; band_idx < band.size(); ++band_idx)
        if (m_triangles[band[band_idx]].get_state() != new_states[band_idx]) {
            m_triangles[band[band_idx]].set_state(new_states[band_idx]);
            ++changed;
        }

    // Merge the small triangles back wherever they ended up with one state.
    for (Triangle &triangle : m_triangles)
        if (triangle.is_split() && triangle.valid())
            remove_useless_children(int(&triangle - &m_triangles.front()));

    return changed;
}

// BBS: add seed_fill_angle parameter
void TriangleSelector::bucket_fill_select_triangles(const Vec3f& hit, int facet_start, const ClippingPlane &clp, float seed_fill_angle, bool propagate, bool force_reselection)
{
    int start_facet_idx = select_unsplit_triangle(hit, facet_start);
    assert(start_facet_idx != -1);
    // Recompute bucket fill only if the cursor is pointing on facet unselected by bucket fill or a clipping plane is active.
    if (start_facet_idx == -1 || (m_triangles[start_facet_idx].is_selected_by_seed_fill() && !force_reselection && !clp.is_active()))
        return;

    assert(!m_triangles[start_facet_idx].is_split());
    EnforcerBlockerType start_facet_state = m_triangles[start_facet_idx].get_state();
    this->seed_fill_unselect_all_triangles();

    if (!propagate) {
        select_by_seed_fill(start_facet_idx);
        return;
    }

    // seed_fill_angle < 0.f to disable edge detection
    const double facet_angle_limit = (seed_fill_angle < 0.f ? -1.f : cos(Geometry::deg2rad(seed_fill_angle))) - EPSILON;

    // Unsubdivided meshes already have the complete adjacency table. Subdivided ones reuse the cached neighbors
    // until the tree changes, so hovering does not rebuild them for the whole mesh on every mouse move.
    const bool         subdivided           = m_triangles.size() != size_t(m_orig_size_indices);
    const auto&        neighbors            = subdivided ? this->all_neighbors().first : m_neighbors;
    const auto&        neighbors_propagated = subdivided ? this->all_neighbors().second : m_neighbors;
    this->begin_visit();
    std::queue<int>    facet_queue;
    std::vector<int>   touching_triangles;

    facet_queue.push(start_facet_idx);
    while (!facet_queue.empty()) {
        int current_facet = facet_queue.front();
        facet_queue.pop();
        assert(!m_triangles[current_facet].is_split());

        if (!is_visited(current_facet)) {
            select_by_seed_fill(current_facet);

            this->get_touching_leaf_triangles(current_facet, neighbors[current_facet], neighbors_propagated[current_facet], touching_triangles);
            for(const int tr_idx : touching_triangles) {
                if (tr_idx < 0 || is_visited(tr_idx) || m_triangles[tr_idx].get_state() != start_facet_state || is_facet_clipped(tr_idx, clp))
                    continue;

                const Vec3f& n1 = m_face_normals[m_triangles[tr_idx].source_triangle];
                const Vec3f& n2 = m_face_normals[m_triangles[current_facet].source_triangle];
                if (seed_fill_angle >= -EPSILON && std::clamp(n1.dot(n2), 0.f, 1.f) < facet_angle_limit)
                    continue;

                assert(!m_triangles[tr_idx].is_split());
                facet_queue.push(tr_idx);
            }
        }

        mark_visited(current_facet);
    }
}

// Orca: with no filter set, painting overwrites everything it touches (the default).
// With a filter set, only triangles already holding one of the filtered states are repainted.
bool TriangleSelector::may_replace_state(EnforcerBlockerType state) const
{
    return m_replace_filter.empty() || std::find(m_replace_filter.begin(), m_replace_filter.end(), state) != m_replace_filter.end();
}

// Selects either the whole triangle (discarding any children it had), or divides
// the triangle recursively, selecting just subtriangles truly inside the circle.
// This is done by an actual recursive call. Returns false if the triangle is
// outside the cursor.
// Called by select_patch() and by itself.
bool TriangleSelector::select_triangle(int facet_idx, EnforcerBlockerType type, bool triangle_splitting)
{
    assert(facet_idx < int(m_triangles.size()));

    if (! m_triangles[facet_idx].valid())
        return false;

    Vec3i32 neighbors = m_neighbors[facet_idx];
    assert(this->verify_triangle_neighbors(m_triangles[facet_idx], neighbors));

    if (! select_triangle_recursive(facet_idx, neighbors, type, triangle_splitting))
        return false;

    // In case that all children are leafs and have the same state now,
    // they may be removed and substituted by the parent triangle.
    remove_useless_children(facet_idx);
    on_triangle_painted(facet_idx);

#ifdef EXPENSIVE_DEBUG_CHECKS
    // Make sure that we did not lose track of invalid triangles.
    assert(m_invalid_triangles == std::count_if(m_triangles.begin(), m_triangles.end(),
               [](const Triangle& tr) { return ! tr.valid(); }));
#endif // EXPENSIVE_DEBUG_CHECKS

    // Do garbage collection maybe?
    if (2*m_invalid_triangles > int(m_triangles.size()))
        garbage_collect();

    return true;
}

// Return child of itriangle at a CCW oriented side (vertexi, vertexj), either first or 2nd part.
// If the side sharing (vertexi, vertexj) is not split, return -1.
int TriangleSelector::neighbor_child(const Triangle &tr, int vertexi, int vertexj, Partition partition) const
{
    if (tr.number_of_split_sides() == 0)
        // If this triangle is not split, then there is no upper / lower subtriangle sharing the edge.
        return -1;

    // Find the triangle edge.
    int edge = tr.verts_idxs[0] == vertexi ? 0 : tr.verts_idxs[1] == vertexi ? 1 : 2;
    assert(tr.verts_idxs[edge] == vertexi);
    assert(tr.verts_idxs[next_idx_modulo(edge, 3)] == vertexj);

    int child_idx;
    if (tr.number_of_split_sides() == 1) {
        if (edge != next_idx_modulo(tr.special_side(), 3))
            // A child may or may not be split at this side.
            return this->neighbor_child(m_triangles[tr.children[edge == tr.special_side() ? 0 : 1]], vertexi, vertexj, partition);
        child_idx = partition == Partition::First ? 0 : 1;
    } else if (tr.number_of_split_sides() == 2) {
        if (edge == next_idx_modulo(tr.special_side(), 3))
            // A child may or may not be split at this side.
            return this->neighbor_child(m_triangles[tr.children[2]], vertexi, vertexj, partition);
        child_idx = edge == tr.special_side() ?
            (partition == Partition::First ? 0 : 1) :
            (partition == Partition::First ? 2 : 0);
    } else {
        assert(tr.number_of_split_sides() == 3);
        assert(tr.special_side() == 0);
        switch(edge) {
        case 0:  child_idx = partition == Partition::First ? 0 : 1; break;
        case 1:  child_idx = partition == Partition::First ? 1 : 2; break;
        default: assert(edge == 2);
                 child_idx = partition == Partition::First ? 2 : 0; break;
        }
    }
    return tr.children[child_idx];
}

// Return child of itriangle at a CCW oriented side (vertexi, vertexj), either first or 2nd part.
// If itriangle == -1 or if the side sharing (vertexi, vertexj) is not split, return -1.
int TriangleSelector::neighbor_child(int itriangle, int vertexi, int vertexj, Partition partition) const
{
    return itriangle == -1 ? -1 : this->neighbor_child(m_triangles[itriangle], vertexi, vertexj, partition);
}

std::pair<int, int> TriangleSelector::triangle_subtriangles(int itriangle, int vertexi, int vertexj) const
{
    return itriangle == -1 ? std::make_pair(-1, -1) : Slic3r::TriangleSelector::triangle_subtriangles(m_triangles[itriangle], vertexi, vertexj);
}

std::pair<int, int> TriangleSelector::triangle_subtriangles(const Triangle &tr, int vertexi, int vertexj)
{
    if (tr.number_of_split_sides() == 0)
        // If this triangle is not split, then there is no subtriangles touching the edge.
        return std::make_pair(-1, -1);

    // Find the triangle edge.
    int edge = tr.verts_idxs[0] == vertexi ? 0 : tr.verts_idxs[1] == vertexi ? 1 : 2;
    assert(tr.verts_idxs[edge] == vertexi);
    assert(tr.verts_idxs[next_idx_modulo(edge, 3)] == vertexj);

    if (tr.number_of_split_sides() == 1) {
        return edge == next_idx_modulo(tr.special_side(), 3) ? std::make_pair(tr.children[0], tr.children[1]) :
                                                                     std::make_pair(tr.children[edge == tr.special_side() ? 0 : 1], -1);
    } else if (tr.number_of_split_sides() == 2) {
        return edge == next_idx_modulo(tr.special_side(), 3) ? std::make_pair(tr.children[2], -1) :
               edge == tr.special_side()                           ? std::make_pair(tr.children[0], tr.children[1]) :
                                                                     std::make_pair(tr.children[2], tr.children[0]);
    } else {
        assert(tr.number_of_split_sides() == 3);
        assert(tr.special_side() == 0);
        return edge == 0 ? std::make_pair(tr.children[0], tr.children[1]) :
               edge == 1 ? std::make_pair(tr.children[1], tr.children[2]) :
                           std::make_pair(tr.children[2], tr.children[0]);
    }

    return std::make_pair(-1, -1);
}

// Return existing midpoint of CCW oriented side (vertexi, vertexj).
// If itriangle == -1 or if the side sharing (vertexi, vertexj) is not split, return -1.
int TriangleSelector::triangle_midpoint(const Triangle &tr, int vertexi, int vertexj) const
{
    if (tr.number_of_split_sides() == 0)
        // If this triangle is not split, then there is no upper / lower subtriangle sharing the edge.
        return -1;

    // Find the triangle edge.
    int edge = tr.verts_idxs[0] == vertexi ? 0 : tr.verts_idxs[1] == vertexi ? 1 : 2;
    assert(tr.verts_idxs[edge] == vertexi);
    assert(tr.verts_idxs[next_idx_modulo(edge, 3)] == vertexj);

    if (tr.number_of_split_sides() == 1) {
        return edge == next_idx_modulo(tr.special_side(), 3) ?
            m_triangles[tr.children[0]].verts_idxs[2] :
            this->triangle_midpoint(m_triangles[tr.children[edge == tr.special_side() ? 0 : 1]], vertexi, vertexj);
    } else if (tr.number_of_split_sides() == 2) {
        return edge == next_idx_modulo(tr.special_side(), 3) ?
                    this->triangle_midpoint(m_triangles[tr.children[2]], vertexi, vertexj) :
               edge == tr.special_side() ?
                    m_triangles[tr.children[0]].verts_idxs[1] :
                    m_triangles[tr.children[1]].verts_idxs[2];
    } else {
        assert(tr.number_of_split_sides() == 3);
        assert(tr.special_side() == 0);
        return
            (edge == 0) ? m_triangles[tr.children[0]].verts_idxs[1] :
            (edge == 1) ? m_triangles[tr.children[1]].verts_idxs[2] :
                          m_triangles[tr.children[2]].verts_idxs[2];
    }
}

// Return existing midpoint of CCW oriented side (vertexi, vertexj).
// If itriangle == -1 or if the side sharing (vertexi, vertexj) is not split, return -1.
int TriangleSelector::triangle_midpoint(int itriangle, int vertexi, int vertexj) const
{
    return itriangle == -1 ? -1 : this->triangle_midpoint(m_triangles[itriangle], vertexi, vertexj);
}

int TriangleSelector::triangle_midpoint_or_allocate(int itriangle, int vertexi, int vertexj)
{
    int midpoint = this->triangle_midpoint(itriangle, vertexi, vertexj);
    if (midpoint == -1) {
        Vec3f c = 0.5f * (m_vertices[vertexi].v + m_vertices[vertexj].v);
#ifdef EXPENSIVE_DEBUG_CHECKS
        // Verify that the vertex is really a new one.
        auto it = std::find_if(m_vertices.begin(), m_vertices.end(), [c](const Vertex &v) {
            return v.ref_cnt > 0 && (v.v - c).norm() < EPSILON; });
        assert(it == m_vertices.end());
#endif // EXPENSIVE_DEBUG_CHECKS
        // Allocate a new vertex, possibly reusing the free list.
        if (m_free_vertices_head == -1) {
            // Allocate a new vertex.
            midpoint = int(m_vertices.size());
            m_vertices.emplace_back(c);
        } else {
            // Reuse a vertex from the free list.
            assert(m_free_vertices_head >= -1 && m_free_vertices_head < int(m_vertices.size()));
            midpoint = m_free_vertices_head;
            memcpy(&m_free_vertices_head, &m_vertices[midpoint].v[0], sizeof(m_free_vertices_head));
            assert(m_free_vertices_head >= -1 && m_free_vertices_head < int(m_vertices.size()));
            m_vertices[midpoint].v = c;
        }
        assert(m_vertices[midpoint].ref_cnt == 0);
    } else {
#ifndef NDEBUG
        Vec3f c1 = 0.5f * (m_vertices[vertexi].v + m_vertices[vertexj].v);
        Vec3f c2 = m_vertices[midpoint].v;
        float d = (c2 - c1).norm();
        assert(std::abs(d) < EPSILON);
#endif // NDEBUG
        assert(m_vertices[midpoint].ref_cnt > 0);
    }
    return midpoint;
}

// Return neighbors of ith child of a triangle given neighbors of the triangle.
// Returns -1 if such a neighbor does not exist at all, or it does not exist
// at the same depth as the ith child.
// Using the same splitting strategy as TriangleSelector::split_triangle()
Vec3i32 TriangleSelector::child_neighbors(const Triangle &tr, const Vec3i32 &neighbors, int child_idx) const
{
    assert(this->verify_triangle_neighbors(tr, neighbors));

    assert(child_idx >= 0 && child_idx <= tr.number_of_split_sides());
    int   i = tr.special_side();
    int   j = next_idx_modulo(i, 3);
    int   k = next_idx_modulo(j, 3);

    Vec3i32 out;
    switch (tr.number_of_split_sides()) {
    case 1:
        switch (child_idx) {
        case 0:
            out(0) = neighbors(i);
            out(1) = this->neighbor_child(neighbors(j), tr.verts_idxs[k], tr.verts_idxs[j], Partition::Second);
            out(2) = tr.children[1];
            break;
        default:
            assert(child_idx == 1);
            out(0) = this->neighbor_child(neighbors(j), tr.verts_idxs[k], tr.verts_idxs[j], Partition::First);
            out(1) = neighbors(k);
            out(2) = tr.children[0];
            break;
        }
        break;

    case 2:
        switch (child_idx) {
        case 0:
            out(0) = this->neighbor_child(neighbors(i), tr.verts_idxs[j], tr.verts_idxs[i], Partition::Second);
            out(1) = tr.children[1];
            out(2) = this->neighbor_child(neighbors(k), tr.verts_idxs[i], tr.verts_idxs[k], Partition::First);
            break;
        case 1:
            assert(child_idx == 1);
            out(0) = this->neighbor_child(neighbors(i), tr.verts_idxs[j], tr.verts_idxs[i], Partition::First);
            out(1) = tr.children[2];
            out(2) = tr.children[0];
            break;
        default:
            assert(child_idx == 2);
            out(0) = neighbors(j);
            out(1) = this->neighbor_child(neighbors(k), tr.verts_idxs[i], tr.verts_idxs[k], Partition::Second);
            out(2) = tr.children[1];
            break;
        }
        break;

    case 3:
        assert(tr.special_side() == 0);
        switch (child_idx) {
        case 0:
            out(0) = this->neighbor_child(neighbors(0), tr.verts_idxs[1], tr.verts_idxs[0], Partition::Second);
            out(1) = tr.children[3];
            out(2) = this->neighbor_child(neighbors(2), tr.verts_idxs[0], tr.verts_idxs[2], Partition::First);
            break;
        case 1:
            out(0) = this->neighbor_child(neighbors(0), tr.verts_idxs[1], tr.verts_idxs[0], Partition::First);
            out(1) = this->neighbor_child(neighbors(1), tr.verts_idxs[2], tr.verts_idxs[1], Partition::Second);
            out(2) = tr.children[3];
            break;
        case 2:
            out(0) = this->neighbor_child(neighbors(1), tr.verts_idxs[2], tr.verts_idxs[1], Partition::First);
            out(1) = this->neighbor_child(neighbors(2), tr.verts_idxs[0], tr.verts_idxs[2], Partition::Second);
            out(2) = tr.children[3];
            break;
        default:
            assert(child_idx == 3);
            out(0) = tr.children[1];
            out(1) = tr.children[2];
            out(2) = tr.children[0];
            break;
        }
        break;

    default:
        assert(false);
    }

    assert(this->verify_triangle_neighbors(tr, neighbors));
    assert(this->verify_triangle_neighbors(m_triangles[tr.children[child_idx]], out));
    return out;
}

// Return neighbors of the ith child of a triangle given neighbors of the triangle.
// If such a neighbor doesn't exist, return the neighbor from the previous depth.
Vec3i32 TriangleSelector::child_neighbors_propagated(const Triangle &tr, const Vec3i32 &neighbors_propagated, int child_idx, const Vec3i32 &child_neighbors) const
{
    int i = tr.special_side();
    int j = next_idx_modulo(i, 3);
    int k = next_idx_modulo(j, 3);

    Vec3i32 out = child_neighbors;
    auto  replace_if_not_exists = [&out, &neighbors_propagated](int index_to_replace, int neighbor_idx) {
        if (out(index_to_replace) == -1)
            out(index_to_replace) = neighbors_propagated(neighbor_idx);
    };

    switch (tr.number_of_split_sides()) {
    case 1:
        switch (child_idx) {
        case 0:
            replace_if_not_exists(0, i);
            replace_if_not_exists(1, j);
            break;
        default:
            assert(child_idx == 1);
            replace_if_not_exists(0, j);
            replace_if_not_exists(1, k);
            break;
        }
        break;

    case 2:
        switch (child_idx) {
        case 0:
            replace_if_not_exists(0, i);
            replace_if_not_exists(2, k);
            break;
        case 1:
            assert(child_idx == 1);
            replace_if_not_exists(0, i);
            break;
        default:
            assert(child_idx == 2);
            replace_if_not_exists(0, j);
            replace_if_not_exists(1, k);
            break;
        }
        break;

    case 3:
        assert(tr.special_side() == 0);
        switch (child_idx) {
        case 0:
            replace_if_not_exists(0, 0);
            replace_if_not_exists(2, 2);
            break;
        case 1:
            replace_if_not_exists(0, 0);
            replace_if_not_exists(1, 1);
            break;
        case 2:
            replace_if_not_exists(0, 1);
            replace_if_not_exists(1, 2);
            break;
        default:
            assert(child_idx == 3);
            break;
        }
        break;

    default: assert(false);
    }

    return out;
}

bool TriangleSelector::select_triangle_recursive(int facet_idx, const Vec3i32 &neighbors, EnforcerBlockerType type, bool triangle_splitting)
{
    assert(facet_idx < int(m_triangles.size()));

    Triangle* tr = &m_triangles[facet_idx];
    if (! tr->valid())
        return false;

    assert(this->verify_triangle_neighbors(*tr, neighbors));

    int num_of_inside_vertices = m_cursor->vertices_inside(*tr, m_vertices);

    if (num_of_inside_vertices == 0
     && ! m_cursor->is_pointer_in_triangle(*tr, m_vertices)
     && ! m_cursor->is_edge_inside_cursor(*tr, m_vertices))
        return false;

    if (num_of_inside_vertices == 3) {
        if (this->has_replace_filter() && tr->is_split()) {
            // Orca: the children may hold a mix of states, so each one has to be tested against
            // the filter separately instead of collapsing the whole triangle into a single state.
            // remove_useless_children() in select_triangle() merges them back if they end up equal.
            int num_of_children = tr->number_of_split_sides() + 1;
            for (int i = 0; i < num_of_children; ++i) {
                select_triangle_recursive(tr->children[i], this->child_neighbors(*tr, neighbors, i), type, triangle_splitting);
                tr = &m_triangles[facet_idx]; // might have been invalidated
            }
        } else if (this->may_replace_state(tr->get_state())) {
            // dump any subdivision and select whole triangle
            undivide_triangle(facet_idx);
            tr->set_state(type);
        }
    } else {
        // the triangle is partially inside, let's recursively divide it
        // (if not already) and try selecting its children.

        if (! tr->is_split() && tr->get_state() == type) {
            // This is leaf triangle that is already of correct type as a whole.
            // No need to split, all children would end up selected anyway.
            return true;
        }

        // Orca: a leaf triangle the replace filter rejects keeps its state and is not subdivided.
        // Returning true keeps the caller's flood fill spreading past it to the triangles behind.
        if (! tr->is_split() && ! this->may_replace_state(tr->get_state()))
            return true;

        if (triangle_splitting)
            split_triangle(facet_idx, neighbors);
        if (!m_triangles[facet_idx].is_split())
            m_triangles[facet_idx].set_state(type);
        tr = &m_triangles[facet_idx]; // might have been invalidated by split_triangle().

        int num_of_children = tr->number_of_split_sides() + 1;
        if (num_of_children != 1) {
            for (int i=0; i<num_of_children; ++i) {
                assert(i < int(tr->children.size()));
                assert(tr->children[i] < int(m_triangles.size()));
                // Recursion, deep first search over the children of this triangle.
                // All children of this triangle were created by splitting a single source triangle of the original mesh.
                select_triangle_recursive(tr->children[i], this->child_neighbors(*tr, neighbors, i), type, triangle_splitting);
                tr = &m_triangles[facet_idx]; // might have been invalidated
            }
        }
    }

    return true;
}

void TriangleSelector::set_facet(int facet_idx, EnforcerBlockerType state)
{
    assert(facet_idx < m_orig_size_indices);
    undivide_triangle(facet_idx);
    assert(! m_triangles[facet_idx].is_split());
    m_triangles[facet_idx].set_state(state);
}

// called by select_patch()->select_triangle()...select_triangle()
// to decide which sides of the triangle to split and to actually split it calling set_division() and perform_split().
void TriangleSelector::split_triangle(int facet_idx, const Vec3i32 &neighbors)
{
    if (m_triangles[facet_idx].is_split()) {
        // The triangle is divided already.
        return;
    }

    Triangle* tr = &m_triangles[facet_idx];
    assert(this->verify_triangle_neighbors(*tr, neighbors));

    EnforcerBlockerType old_type = tr->get_state();

    // If we got here, we are about to actually split the triangle.
    const double limit_squared = m_edge_limit_sqr;

    std::array<int, 3>& facet = tr->verts_idxs;
    std::array<const stl_vertex*, 3> pts = { &m_vertices[facet[0]].v,
                                             &m_vertices[facet[1]].v,
                                             &m_vertices[facet[2]].v};
    std::array<stl_vertex, 3> pts_transformed; // must stay in scope of pts !!!

    // In case the object is non-uniformly scaled, transform the
    // points to world coords.
    if (! m_cursor->uniform_scaling) {
        for (size_t i=0; i<pts.size(); ++i) {
            pts_transformed[i] = m_cursor->trafo * (*pts[i]);
            pts[i] = &pts_transformed[i];
        }
    }

    std::array<double, 3> sides = {(*pts[2] - *pts[1]).squaredNorm(),
                                   (*pts[0] - *pts[2]).squaredNorm(),
                                   (*pts[1] - *pts[0]).squaredNorm()};

    boost::container::small_vector<int, 3> sides_to_split;
    int side_to_keep = -1;
    for (int pt_idx = 0; pt_idx<3; ++pt_idx) {
        if (sides[pt_idx] > limit_squared)
            sides_to_split.push_back(pt_idx);
        else
            side_to_keep = pt_idx;
    }
    if (sides_to_split.empty()) {
        // This shall be unselected.
        tr->set_division(0, 0);
        return;
    }

    // Save how the triangle will be split. Second argument makes sense only for one
    // or two split sides, otherwise the value is ignored.
    tr->set_division(int(sides_to_split.size()),
        sides_to_split.size() == 2 ? side_to_keep : sides_to_split[0]);

    perform_split(facet_idx, neighbors, old_type);
}

// Is pointer in a triangle?
bool TriangleSelector::Cursor::is_pointer_in_triangle(const Triangle &tr, const std::vector<Vertex> &vertices) const {
    const Vec3f& p1 = vertices[tr.verts_idxs[0]].v;
    const Vec3f& p2 = vertices[tr.verts_idxs[1]].v;
    const Vec3f& p3 = vertices[tr.verts_idxs[2]].v;
    return this->is_pointer_in_triangle(p1, p2, p3);
}

// Determine whether this facet is potentially visible (still can be obscured).
bool TriangleSelector::Cursor::is_facet_visible(const Cursor &cursor, int facet_idx, const std::vector<Vec3f> &face_normals)
{
    assert(facet_idx < int(face_normals.size()));
    Vec3f n = face_normals[facet_idx];
    if (!cursor.uniform_scaling)
        n = cursor.trafo_normal * n;
    return n.dot(cursor.dir) < 0.f;
}

// How many vertices of a triangle are inside the circle?
int TriangleSelector::Cursor::vertices_inside(const Triangle &tr, const std::vector<Vertex> &vertices) const
{
    int inside = 0;
    for (size_t i = 0; i < 3; ++i)
        if (this->is_mesh_point_inside(vertices[tr.verts_idxs[i]].v))
            ++inside;

    return inside;
}

// Is any edge inside Sphere cursor?
bool TriangleSelector::Sphere::is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const
{
    std::array<Vec3f, 3> pts;
    for (int i = 0; i < 3; ++i) {
        pts[i] = vertices[tr.verts_idxs[i]].v;
        if (!this->uniform_scaling)
            pts[i] = this->trafo * pts[i];
    }

    for (int side = 0; side < 3; ++side) {
        const Vec3f &edge_a = pts[side];
        const Vec3f &edge_b = pts[side < 2 ? side + 1 : 0];
        if (test_line_inside_sphere(edge_a, edge_b, this->center, this->radius))
            return true;
    }
    return false;
}

// Is edge inside cursor?
bool TriangleSelector::Circle::is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const
{
    std::array<Vec3f, 3> pts;
    for (int i = 0; i < 3; ++i) {
        pts[i] = vertices[tr.verts_idxs[i]].v;
        if (!this->uniform_scaling)
            pts[i] = this->trafo * pts[i];
    }

    const Vec3f &p = this->center;
    for (int side = 0; side < 3; ++side) {
        const Vec3f &a      = pts[side];
        const Vec3f &b      = pts[side < 2 ? side + 1 : 0];
        Vec3f        s      = (b - a).normalized();
        float        t      = (p - a).dot(s);
        Vec3f        vector = a + t * s - p;

        // vector is 3D vector from center to the intersection. What we want to
        // measure is length of its projection onto plane perpendicular to dir.
        float dist_sqr = vector.squaredNorm() - std::pow(vector.dot(this->dir), 2.f);
        if (dist_sqr < this->radius_sqr && t >= 0.f && t <= (b - a).norm())
            return true;
    }
    return false;
}

// BBS
bool TriangleSelector::HeightRange::is_pointer_in_triangle(const Vec3f& p1_, const Vec3f& p2_, const Vec3f& p3_) const
{
    return false;
}

bool TriangleSelector::HeightRange::is_mesh_point_inside(const Vec3f& point) const
{
    // just use 40% edge limit as tolerance
    const Vec3f transformed_point = trafo * point;
    float top_z = m_z_world + m_height + BandTolerance;
    float bot_z = m_z_world - BandTolerance;

    return transformed_point.z() > bot_z && transformed_point.z() < top_z;
}

bool TriangleSelector::HeightRange::is_edge_inside_cursor(const Triangle& tr, const std::vector<Vertex>& vertices) const
{
    // The full depth band uses the same tolerance as the vertex test above. Otherwise a facet whose vertices all
    // sit just outside the band edge is rejected here even though is_mesh_point_inside() would accept them.
    const float tolerance = m_full_depth ? BandTolerance : float(EPSILON);
    float top_z = m_z_world + m_height + tolerance;
    float bot_z = m_z_world - tolerance;
    std::array<Vec3f, 3> pts;
    for (int i = 0; i < 3; ++i) {
        pts[i] = vertices[tr.verts_idxs[i]].v;
        pts[i] = this->trafo * pts[i];
    }

    return !((pts[0].z() < bot_z && pts[1].z() < bot_z && pts[2].z() < bot_z) ||
             (pts[0].z() > top_z && pts[1].z() > top_z && pts[2].z() > top_z));
}

// Recursively remove all subtriangles.
void TriangleSelector::undivide_triangle(int facet_idx)
{
    assert(facet_idx < int(m_triangles.size()));
    Triangle& tr = m_triangles[facet_idx];

    if (tr.is_split()) {
        ++m_topology_revision;
        for (int i = 0; i <= tr.number_of_split_sides(); ++i) {
            int       child    = tr.children[i];
            Triangle &child_tr = m_triangles[child];
            assert(child_tr.valid());
            undivide_triangle(child);
            for (int j = 0; j < 3; ++j) {
                int     iv = child_tr.verts_idxs[j];
                Vertex &v  = m_vertices[iv];
                assert(v.ref_cnt > 0);
                if (-- v.ref_cnt == 0) {
                    // Release this vertex.
                    // Chain released vertices into a linked list through ref_cnt.
                    assert(m_free_vertices_head >= -1 && m_free_vertices_head < int(m_vertices.size()));
                    memcpy(&m_vertices[iv].v[0], &m_free_vertices_head, sizeof(m_free_vertices_head));
                    m_free_vertices_head = iv;
                    assert(m_free_vertices_head >= -1 && m_free_vertices_head < int(m_vertices.size()));
                }
            }
            // Chain released triangles into a linked list through children[0].
            assert(child_tr.valid());
            child_tr.m_valid = false;
            assert(m_free_triangles_head >= -1 && m_free_triangles_head < int(m_triangles.size()));
            assert(m_free_triangles_head == -1 || ! m_triangles[m_free_triangles_head].valid());
            child_tr.children[0] = m_free_triangles_head;
            m_free_triangles_head = child;
            assert(m_free_triangles_head >= -1 && m_free_triangles_head < int(m_triangles.size()));
            ++m_invalid_triangles;
        }
        tr.set_division(0, 0); // not split
    }
}

void TriangleSelector::remove_useless_children(int facet_idx)
{
    // Check that all children are leafs of the same type. If not, try to
    // make them (recursive call). Remove them if sucessful.

    assert(facet_idx < int(m_triangles.size()) && m_triangles[facet_idx].valid());
    Triangle& tr = m_triangles[facet_idx];

    if (! tr.is_split()) {
        // This is a leaf, there nothing to do. This can happen during the
        // first (non-recursive call). Shouldn't otherwise.
        return;
    }

    // Call this for all non-leaf children.
    for (int child_idx=0; child_idx<=tr.number_of_split_sides(); ++child_idx) {
        assert(child_idx < int(m_triangles.size()) && m_triangles[child_idx].valid());
        if (m_triangles[tr.children[child_idx]].is_split())
            remove_useless_children(tr.children[child_idx]);
    }


    // Return if a child is not leaf or two children differ in type.
    EnforcerBlockerType first_child_type = EnforcerBlockerType::NONE;
    for (int child_idx=0; child_idx<=tr.number_of_split_sides(); ++child_idx) {
        if (m_triangles[tr.children[child_idx]].is_split())
            return;
        if (child_idx == 0)
            first_child_type = m_triangles[tr.children[0]].get_state();
        else if (m_triangles[tr.children[child_idx]].get_state() != first_child_type)
            return;
    }

    // If we got here, the children can be removed.
    undivide_triangle(facet_idx);
    tr.set_state(first_child_type);
}

void TriangleSelector::garbage_collect()
{
    ++m_topology_revision;
    // First make a map from old to new triangle indices.
    int new_idx = m_orig_size_indices;
    std::vector<int> new_triangle_indices(m_triangles.size(), -1);
    for (int i = m_orig_size_indices; i<int(m_triangles.size()); ++i)
        if (m_triangles[i].valid())
            new_triangle_indices[i] = new_idx ++;

    // Now we know which vertices are not referenced anymore. Make a map
    // from old idxs to new ones, like we did for triangles.
    new_idx = m_orig_size_vertices;
    std::vector<int> new_vertices_indices(m_vertices.size(), -1);
    for (int i=m_orig_size_vertices; i<int(m_vertices.size()); ++i) {
        assert(m_vertices[i].ref_cnt >= 0);
        if (m_vertices[i].ref_cnt != 0)
            new_vertices_indices[i] = new_idx ++;
    }

    // We can remove all invalid triangles and vertices that are no longer referenced.
    m_triangles.erase(std::remove_if(m_triangles.begin()+m_orig_size_indices, m_triangles.end(),
                          [](const Triangle& tr) { return ! tr.valid(); }),
                      m_triangles.end());
    m_vertices.erase(std::remove_if(m_vertices.begin()+m_orig_size_vertices, m_vertices.end(),
                          [](const Vertex& vert) { return vert.ref_cnt == 0; }),
                      m_vertices.end());

    // Now go through all remaining triangles and update changed indices.
    for (Triangle& tr : m_triangles) {
        assert(tr.valid());

        if (tr.is_split()) {
            // There are children. Update their indices.
            for (int j=0; j<=tr.number_of_split_sides(); ++j) {
                assert(new_triangle_indices[tr.children[j]] != -1);
                tr.children[j] = new_triangle_indices[tr.children[j]];
            }
        }

        // Update indices into m_vertices. The original vertices are never
        // touched and need not be reindexed.
        for (int& idx : tr.verts_idxs) {
            if (idx >= m_orig_size_vertices) {
                assert(new_vertices_indices[idx] != -1);
                idx = new_vertices_indices[idx];
            }
        }
    }

    m_invalid_triangles = 0;
    m_free_triangles_head = -1;
    m_free_vertices_head = -1;
}

void TriangleSelector::remap_triangle_state(const EnforcerBlockerStateMap& state_map)
{
    if (m_triangles.empty())
        return;

    tbb::parallel_for(tbb::blocked_range<size_t>(0, m_triangles.size()), [this, &state_map](const tbb::blocked_range<size_t>& range) {
        for (size_t i = range.begin(); i != range.end(); ++i) {
            Triangle& tr = m_triangles[i];
            if (tr.valid() && !tr.is_split()) {
                const auto current_state = static_cast<size_t>(tr.get_state());
                tr.set_state(state_map[current_state]);
            }
        }
    });
}

TriangleSelector::TriangleSelector(const TriangleMesh& mesh, float edge_limit)
    : m_mesh{mesh}, m_neighbors(its_face_neighbors(mesh.its)), m_face_normals(its_face_normals(mesh.its)), m_edge_limit(edge_limit)
{
    reset();
}

void TriangleSelector::reset()
{
    ++m_topology_revision;
    m_seed_fill_roots.clear();
    m_seed_fill_root_flags.clear();
    m_vertices.clear();
    m_triangles.clear();
    m_invalid_triangles = 0;
    m_free_triangles_head = -1;
    m_free_vertices_head = -1;
    // Leave room for brush subdivision so the first stroke does not have to
    // copy a dense mesh's entire vertex and triangle arrays.
    const auto subdivision_capacity = [](size_t size) { return size + std::max(size / 16, std::min(size, size_t(1024))); };
    m_vertices.reserve(subdivision_capacity(m_mesh.its.vertices.size()));
    for (const stl_vertex& vert : m_mesh.its.vertices)
        m_vertices.emplace_back(vert);
    m_triangles.reserve(subdivision_capacity(m_mesh.its.indices.size()));
    for (size_t i = 0; i < m_mesh.its.indices.size(); ++i) {
        const stl_triangle_vertex_indices &ind = m_mesh.its.indices[i];
        push_triangle(ind[0], ind[1], ind[2], int(i));
    }
    m_orig_size_vertices = int(m_vertices.size());
    m_orig_size_indices  = int(m_triangles.size());
}

void TriangleSelector::set_edge_limit(float edge_limit)
{
    m_edge_limit_sqr = std::pow(edge_limit, 2.f);
}

int TriangleSelector::push_triangle(int a, int b, int c, int source_triangle, const EnforcerBlockerType state)
{
    ++m_topology_revision;
    for (int i : {a, b, c}) {
        assert(i >= 0 && i < int(m_vertices.size()));
        ++m_vertices[i].ref_cnt;
    }
    int idx;
    if (m_free_triangles_head == -1) {
        // Allocate a new triangle.
        assert(m_invalid_triangles == 0);
        idx = int(m_triangles.size());
        m_triangles.emplace_back(a, b, c, source_triangle, state);
    } else {
        // Reuse triangle from the free list.
        assert(m_free_triangles_head >= -1 && m_free_triangles_head < int(m_triangles.size()));
        assert(! m_triangles[m_free_triangles_head].valid());
        assert(m_invalid_triangles > 0);
        idx = m_free_triangles_head;
        m_free_triangles_head = m_triangles[idx].children[0];
        -- m_invalid_triangles;
        assert(m_free_triangles_head >= -1 && m_free_triangles_head < int(m_triangles.size()));
        assert(m_free_triangles_head == -1 || ! m_triangles[m_free_triangles_head].valid());
        assert(m_invalid_triangles >= 0);
        assert((m_invalid_triangles == 0) == (m_free_triangles_head == -1));
        m_triangles[idx] = {a, b, c, source_triangle, state};
    }
    assert(m_triangles[idx].valid());
    return idx;
}

// called by deserialize() and select_patch()->select_triangle()->...select_triangle()->split_triangle()
// Split a triangle based on Triangle::number_of_split_sides() and Triangle::special_side()
// by allocating child triangles and midpoint vertices.
// Midpoint vertices are possibly reused by traversing children of neighbor triangles.
void TriangleSelector::perform_split(int facet_idx, const Vec3i32 &neighbors, EnforcerBlockerType old_state)
{
    // Reserve space for the new triangles upfront, so that the reference to this triangle will not change.
    {
        size_t num_triangles_new = m_triangles.size() + m_triangles[facet_idx].number_of_split_sides() + 1;
        if (m_triangles.capacity() < num_triangles_new)
            m_triangles.reserve(next_highest_power_of_2(num_triangles_new));
    }

    Triangle &tr = m_triangles[facet_idx];
    assert(tr.is_split());

    // indices of triangle vertices
#ifdef NDEBUG
    boost::container::small_vector<int, 6> verts_idxs;
#else // NDEBUG
    // For easier debugging.
    std::vector<int> verts_idxs;
    verts_idxs.reserve(6);
#endif // NDEBUG
    for (int j=0, idx = tr.special_side(); j<3; ++j, idx = next_idx_modulo(idx, 3))
        verts_idxs.push_back(tr.verts_idxs[idx]);

    auto get_alloc_vertex = [this, &neighbors, &verts_idxs](int edge, int i1, int i2) -> int {
        return this->triangle_midpoint_or_allocate(neighbors(edge), verts_idxs[i1], verts_idxs[i2]);
    };

    int ichild = 0;
    switch (tr.number_of_split_sides()) {
    case 1:
        verts_idxs.insert(verts_idxs.begin()+2, get_alloc_vertex(next_idx_modulo(tr.special_side(), 3), 2, 1));
        tr.children[ichild ++] = push_triangle(verts_idxs[0], verts_idxs[1], verts_idxs[2], tr.source_triangle, old_state);
        tr.children[ichild   ] = push_triangle(verts_idxs[2], verts_idxs[3], verts_idxs[0], tr.source_triangle, old_state);
        break;

    case 2:
        verts_idxs.insert(verts_idxs.begin()+1, get_alloc_vertex(tr.special_side(), 1, 0));
        verts_idxs.insert(verts_idxs.begin()+4, get_alloc_vertex(prev_idx_modulo(tr.special_side(), 3), 0, 3));
        tr.children[ichild ++] = push_triangle(verts_idxs[0], verts_idxs[1], verts_idxs[4], tr.source_triangle, old_state);
        tr.children[ichild ++] = push_triangle(verts_idxs[1], verts_idxs[2], verts_idxs[4], tr.source_triangle, old_state);
        tr.children[ichild   ] = push_triangle(verts_idxs[2], verts_idxs[3], verts_idxs[4], tr.source_triangle, old_state);
        break;

    case 3:
        assert(tr.special_side() == 0);
        verts_idxs.insert(verts_idxs.begin()+1, get_alloc_vertex(0, 1, 0));
        verts_idxs.insert(verts_idxs.begin()+3, get_alloc_vertex(1, 3, 2));
        verts_idxs.insert(verts_idxs.begin()+5, get_alloc_vertex(2, 0, 4));
        tr.children[ichild ++] = push_triangle(verts_idxs[0], verts_idxs[1], verts_idxs[5], tr.source_triangle, old_state);
        tr.children[ichild ++] = push_triangle(verts_idxs[1], verts_idxs[2], verts_idxs[3], tr.source_triangle, old_state);
        tr.children[ichild ++] = push_triangle(verts_idxs[3], verts_idxs[4], verts_idxs[5], tr.source_triangle, old_state);
        tr.children[ichild   ] = push_triangle(verts_idxs[1], verts_idxs[3], verts_idxs[5], tr.source_triangle, old_state);
        break;

    default:
        break;
    }

#ifndef NDEBUG
    assert(this->verify_triangle_neighbors(tr, neighbors));
    for (int i = 0; i <= tr.number_of_split_sides(); ++i) {
        Vec3i32 n = this->child_neighbors(tr, neighbors, i);
        assert(this->verify_triangle_neighbors(m_triangles[tr.children[i]], n));
    }
#endif // NDEBUG
}

bool TriangleSelector::has_facets(EnforcerBlockerType state) const
{
    for (const Triangle& tr : m_triangles)
        if (tr.valid() && ! tr.is_split() && tr.get_state() == state)
            return true;
    return false;
}

int TriangleSelector::num_facets(EnforcerBlockerType state) const
{
    int cnt = 0;
    for (const Triangle& tr : m_triangles)
        if (tr.valid() && ! tr.is_split() && tr.get_state() == state)
            ++ cnt;
    return cnt;
}

std::vector<bool> TriangleSelector::get_used_states() const
{
    std::vector<bool> used;
    for (const Triangle& tr : m_triangles)
        if (tr.valid() && !tr.is_split()) {
            const size_t state = size_t(tr.get_state());
            if (state >= used.size())
                used.resize(state + 1, false);
            used[state] = true;
        }
    return used;
}

indexed_triangle_set TriangleSelector::get_facets(EnforcerBlockerType state) const
{
    indexed_triangle_set out;
    std::vector<int> vertex_map(m_vertices.size(), -1);
    for (const Triangle& tr : m_triangles) {
        if (tr.valid() && ! tr.is_split() && tr.get_state() == state) {
            stl_triangle_vertex_indices indices;
            for (int i=0; i<3; ++i) {
                int j = tr.verts_idxs[i];
                if (vertex_map[j] == -1) {
                    vertex_map[j] = int(out.vertices.size());
                    out.vertices.emplace_back(m_vertices[j].v);
                }
                indices[i] = vertex_map[j];
            }
            out.indices.emplace_back(indices);
        }
    }
    return out;
}

// BBS
void TriangleSelector::get_facets(std::vector<indexed_triangle_set>& facets_per_type) const
{
    facets_per_type.clear();

    int max_state = int(EnforcerBlockerType::NONE);
    for (const Triangle& tr : m_triangles)
        if (tr.valid() && !tr.is_split())
            max_state = std::max(max_state, int(tr.get_state()));

    // Thumbnail generation needs every color. Bucket leaves once instead of
    // scanning the entire mesh for each (possibly unused) filament ID.
    std::vector<std::vector<const Triangle*>> triangles_per_type(max_state + 1);
    for (const Triangle& tr : m_triangles)
        if (tr.valid() && !tr.is_split())
            triangles_per_type[int(tr.get_state())].push_back(&tr);

    facets_per_type.resize(max_state + 1);
    std::vector<int> vertex_map(m_vertices.size(), -1);
    for (int type = int(EnforcerBlockerType::NONE); type <= max_state; ++type) {
        indexed_triangle_set& its = facets_per_type[type];
        its.indices.reserve(triangles_per_type[type].size());
        for (const Triangle* triangle : triangles_per_type[type]) {
            const Triangle&             tr = *triangle;
            stl_triangle_vertex_indices indices;
            for (int i = 0; i < 3; ++i) {
                int j = tr.verts_idxs[i];
                if (vertex_map[j] == -1) {
                    vertex_map[j] = int(its.vertices.size());
                    its.vertices.emplace_back(m_vertices[j].v);
                }
                indices[i] = vertex_map[j];
            }
            its.indices.emplace_back(indices);
        }
        // Only vertices touched by this color need clearing before the next.
        for (const Triangle* triangle : triangles_per_type[type])
            for (int vertex_idx : triangle->verts_idxs)
                vertex_map[vertex_idx] = -1;
    }
}

indexed_triangle_set TriangleSelector::get_facets_strict(EnforcerBlockerType state) const
{
    indexed_triangle_set out;

    size_t num_vertices = 0;
    for (const Vertex &v : m_vertices)
        if (v.ref_cnt > 0)
            ++ num_vertices;
    out.vertices.reserve(num_vertices);
    std::vector<int> vertex_map(m_vertices.size(), -1);
    for (size_t i = 0; i < m_vertices.size(); ++ i)
        if (const Vertex &v = m_vertices[i]; v.ref_cnt > 0) {
            vertex_map[i] = int(out.vertices.size());
            out.vertices.emplace_back(v.v);
        }

    for (int itriangle = 0; itriangle < m_orig_size_indices; ++ itriangle)
        this->get_facets_strict_recursive(m_triangles[itriangle], m_neighbors[itriangle], state, out.indices);

    for (auto &triangle : out.indices)
        for (int i = 0; i < 3; ++ i)
            triangle(i) = vertex_map[triangle(i)];

    return out;
}

void TriangleSelector::get_facets_strict_recursive(
    const Triangle                              &tr,
    const Vec3i32                                 &neighbors,
    EnforcerBlockerType                          state,
    std::vector<stl_triangle_vertex_indices>    &out_triangles) const
{
    if (tr.is_split()) {
        for (int i = 0; i <= tr.number_of_split_sides(); ++ i)
            this->get_facets_strict_recursive(
                m_triangles[tr.children[i]],
                this->child_neighbors(tr, neighbors, i),
                state, out_triangles);
    } else if (tr.get_state() == state)
        this->get_facets_split_by_tjoints({tr.verts_idxs[0], tr.verts_idxs[1], tr.verts_idxs[2]}, neighbors, out_triangles);
}

void TriangleSelector::get_facets_split_by_tjoints(const Vec3i32 &vertices, const Vec3i32 &neighbors, std::vector<stl_triangle_vertex_indices> &out_triangles) const
{
// Export this triangle, but first collect the T-joint vertices along its edges.
    Vec3i32 midpoints(
        this->triangle_midpoint(neighbors(0), vertices(1), vertices(0)),
        this->triangle_midpoint(neighbors(1), vertices(2), vertices(1)),
        this->triangle_midpoint(neighbors(2), vertices(0), vertices(2)));
    int splits = (midpoints(0) != -1) + (midpoints(1) != -1) + (midpoints(2) != -1);
    switch (splits) {
    case 0:
        // Just emit this triangle.
        out_triangles.emplace_back(vertices(0), vertices(1), vertices(2));
        break;
    case 1:
    {
        // Split to two triangles
        int i = midpoints(0) != -1 ? 2 : midpoints(1) != -1 ? 0 : 1;
        int j = next_idx_modulo(i, 3);
        int k = next_idx_modulo(j, 3);
        this->get_facets_split_by_tjoints(
            { vertices(i), vertices(j), midpoints(j) },
            { neighbors(i),
              this->neighbor_child(neighbors(j), vertices(k), vertices(j), Partition::Second),
              -1 },
              out_triangles);
        this->get_facets_split_by_tjoints(
            { midpoints(j), vertices(k), vertices(i) },
            { this->neighbor_child(neighbors(j), vertices(k), vertices(j), Partition::First),
              neighbors(k),
              -1 },
              out_triangles);
        break;
    }
    case 2:
    {
        // Split to three triangles.
        int i = midpoints(0) == -1 ? 2 : midpoints(1) == -1 ? 0 : 1;
        int j = next_idx_modulo(i, 3);
        int k = next_idx_modulo(j, 3);
        this->get_facets_split_by_tjoints(
            { vertices(i), midpoints(i), midpoints(k) },
            { this->neighbor_child(neighbors(i), vertices(j), vertices(i), Partition::Second),
              -1,
              this->neighbor_child(neighbors(k), vertices(i), vertices(k), Partition::First) },
              out_triangles);
        this->get_facets_split_by_tjoints(
            { midpoints(i), vertices(j), midpoints(k) },
            { this->neighbor_child(neighbors(i), vertices(j), vertices(i), Partition::First),
              -1, -1 },
              out_triangles);
        this->get_facets_split_by_tjoints(
            { vertices(j), vertices(k), midpoints(k) },
            { neighbors(j),
              this->neighbor_child(neighbors(k), vertices(i), vertices(k), Partition::Second),
              -1 },
              out_triangles);
        break;
    }
    default:
        assert(splits == 3);
        // Split to 4 triangles.
        this->get_facets_split_by_tjoints(
            { vertices(0), midpoints(0), midpoints(2) },
            { this->neighbor_child(neighbors(0), vertices(1), vertices(0), Partition::Second),
              -1, 
              this->neighbor_child(neighbors(2), vertices(0), vertices(2), Partition::First) },
              out_triangles);
        this->get_facets_split_by_tjoints(
            { midpoints(0), vertices(1), midpoints(1) },
            { this->neighbor_child(neighbors(0), vertices(1), vertices(0), Partition::First),
              this->neighbor_child(neighbors(1), vertices(2), vertices(1), Partition::Second),
              -1 },
              out_triangles);
        this->get_facets_split_by_tjoints(
            { midpoints(1), vertices(2), midpoints(2) },
            { this->neighbor_child(neighbors(1), vertices(2), vertices(1), Partition::First),
              this->neighbor_child(neighbors(2), vertices(0), vertices(2), Partition::Second),
              -1 },
              out_triangles);
        out_triangles.emplace_back(midpoints);
        break;
    }
}

std::vector<Vec2i32> TriangleSelector::get_seed_fill_contour() const {
    // The outline is drawn anew whenever the area under the cursor changes. Chunks are joined in their original order.
    constexpr size_t                  chunk_size = 8192;
    std::vector<std::vector<Vec2i32>> chunks((m_seed_fill_roots.size() + chunk_size - 1) / chunk_size);
    tbb::parallel_for(size_t(0), chunks.size(), [&](size_t chunk) {
        const size_t last = std::min(m_seed_fill_roots.size(), (chunk + 1) * chunk_size);
        for (size_t i = chunk * chunk_size; i < last; ++i) {
            const int     facet_idx = m_seed_fill_roots[i];
            const Vec3i32 neighbors = m_neighbors[facet_idx];
            assert(this->verify_triangle_neighbors(m_triangles[facet_idx], neighbors));
            this->get_seed_fill_contour_recursive(facet_idx, neighbors, neighbors, chunks[chunk]);
        }
    });

    size_t edges_count = 0;
    for (const std::vector<Vec2i32> &chunk : chunks)
        edges_count += chunk.size();
    std::vector<Vec2i32> edges_out;
    edges_out.reserve(edges_count);
    for (const std::vector<Vec2i32> &chunk : chunks)
        edges_out.insert(edges_out.end(), chunk.begin(), chunk.end());
    return edges_out;
}

void TriangleSelector::get_seed_fill_contour_recursive(const int facet_idx, const Vec3i32 &neighbors, const Vec3i32 &neighbors_propagated, std::vector<Vec2i32> &edges_out) const {
    assert(facet_idx != -1 && facet_idx < int(m_triangles.size()));
    assert(this->verify_triangle_neighbors(m_triangles[facet_idx], neighbors));
    const Triangle *tr = &m_triangles[facet_idx];
    if (!tr->valid())
        return;

    if (tr->is_split()) {
        int num_of_children = tr->number_of_split_sides() + 1;
        if (num_of_children != 1) {
            for (int i = 0; i < num_of_children; ++i) {
                assert(i < int(tr->children.size()));
                assert(tr->children[i] < int(m_triangles.size()));
                // Recursion, deep first search over the children of this triangle.
                // All children of this triangle were created by splitting a single source triangle of the original mesh.
                const Vec3i32 child_neighbors = this->child_neighbors(*tr, neighbors, i);
                this->get_seed_fill_contour_recursive(tr->children[i], child_neighbors,
                                                      this->child_neighbors_propagated(*tr, neighbors_propagated, i, child_neighbors), edges_out);
            }
        }
    } else if (tr->is_selected_by_seed_fill()) {
        Vec3i32 vertices = {m_triangles[facet_idx].verts_idxs[0], m_triangles[facet_idx].verts_idxs[1], m_triangles[facet_idx].verts_idxs[2]};
        append_touching_edges(neighbors(0), vertices(1), vertices(0), edges_out);
        append_touching_edges(neighbors(1), vertices(2), vertices(1), edges_out);
        append_touching_edges(neighbors(2), vertices(0), vertices(2), edges_out);

        // It appends the edges that are touching the triangle only by part of the edge that means the triangles are from lower depth.
        for (int idx = 0; idx < 3; ++idx)
            if (int neighbor_tr_idx = neighbors_propagated(idx); neighbor_tr_idx != -1 && !m_triangles[neighbor_tr_idx].is_split() && !m_triangles[neighbor_tr_idx].is_selected_by_seed_fill())
                edges_out.emplace_back(vertices(idx), vertices(next_idx_modulo(idx, 3)));
    }
}

// Orca: calls fn(begin, end) in parallel for blocks covering bits 0 .. num_bits. All blocks start at a multiple of 64
// bits, so two of them never write to the same storage word of a std::vector<bool>.
template<class Fn> static void for_each_bit_block(size_t num_bits, Fn &&fn)
{
    constexpr size_t block_size = size_t(1) << 16;
    static_assert(block_size % 64 == 0);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, (num_bits + block_size - 1) / block_size, 1), [&](const tbb::blocked_range<size_t> &range) {
        for (size_t block = range.begin(); block < range.end(); ++block)
            fn(block * block_size, std::min(num_bits, (block + 1) * block_size));
    });
}

std::vector<uint64_t> TriangleSelector::TriangleSplittingData::pack_bits(const std::vector<bool> &bits)
{
    std::vector<uint64_t> words((bits.size() + 63) / 64, 0);
    for_each_bit_block(bits.size(), [&](size_t begin, size_t end) {
        for (size_t word_begin = begin; word_begin < end; word_begin += 64) {
            uint64_t     word     = 0;
            const size_t num_bits = std::min<size_t>(64, end - word_begin);
            for (size_t i = 0; i < num_bits; ++i)
                word |= uint64_t(bits[word_begin + i]) << i;
            words[word_begin / 64] = word;
        }
    });
    return words;
}

void TriangleSelector::TriangleSplittingData::unpack_bits(const std::vector<uint64_t> &words, uint64_t num_bits, std::vector<bool> &bits)
{
    bits.assign(num_bits, false);
    for_each_bit_block(num_bits, [&](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i)
            if ((words[i / 64] >> (i % 64)) & 1)
                bits[i] = true;
    });
}

TriangleSelector::TriangleSplittingData TriangleSelector::serialize() const {
    // Each original triangle of the mesh is assigned a number encoding its state
    // or how it is split. Each triangle is encoded by 4 bits (xxyy) or by
    // 4 bits plus one or more extension nibbles:
    // leaf triangle: xx = EnforcerBlockerType (Only values 0, 1, and 2. Value 3 is used as an indicator for additional 4 bits.), yy = 0
    // leaf triangle: xx = 0b11, yy = 0b00, zzzz... = EnforcerBlockerType (subtracted by 3) in base-15 chunks
    // non-leaf:      xx = special side, yy = number of split sides
    // These are bitwise appended and formed into one 64-bit integer.

    // The function returns a map from original triangle indices to
    // stream of bits encoding state and offsprings.

    // Orca: the trees of the original triangles are independent, so ranges of them are encoded in parallel into packed
    // words and then joined in order. The result does not depend on the number of threads.
    struct RangeSerializer {
        const TriangleSelector               &selector;
        // Bit offsets are relative to the start of this range.
        std::vector<TriangleBitStreamMapping> triangles_to_split;
        std::vector<uint64_t>                 words;
        size_t                                num_bits { 0 };
        std::array<bool, size_t(EnforcerBlockerType::ExtruderMax) + 1> used_states {};

        // Everything is written in groups of four bits, so a group never crosses a word boundary.
        void push_nibble(unsigned int nibble)
        {
            assert(nibble < 16);
            const size_t shift = num_bits % 64;
            if (shift == 0)
                words.emplace_back(0);
            words.back() |= uint64_t(nibble) << shift;
            num_bits += 4;
        }

        void serialize(int facet_idx)
        {
            const Triangle &tr = selector.m_triangles[facet_idx];

            // Always save number of split sides. It is zero for unsplit triangles.
            const int split_sides = tr.number_of_split_sides();
            assert(split_sides >= 0 && split_sides <= 3);

            if (split_sides) {
                // If this triangle is split, save which side is split (in case
                // of one split) or kept (in case of two splits). The value will
                // be ignored for 3-side split.
                assert(tr.special_side() >= 0 && tr.special_side() <= 3);
                push_nibble(unsigned(split_sides) | (unsigned(tr.special_side() & 0b11) << 2));
                // Now save all children.
                // Serialized in reverse order for compatibility with PrusaSlicer 2.3.1.
                for (int child_idx = split_sides; child_idx >= 0; --child_idx)
                    this->serialize(tr.children[child_idx]);
            } else {
                // In case this is leaf, we better save information about its state.
                int n = int(tr.get_state());
                if (n >= 0 && n < int(used_states.size()))
                    used_states[n] = true;

                if (n >= 3) {
                    // Store "11" plus one or more 4-bit chunks of (n - 3), where
                    // 0b1111 indicates that another chunk follows.
                    push_nibble(0b1100);
                    for (n -= 3; n >= 15; n -= 15)
                        push_nibble(0b1111);
                    push_nibble(unsigned(n));
                } else {
                    // Simple case, compatible with PrusaSlicer 2.3.1 and older for storing paint on supports and seams.
                    // Store 2 bits of n.
                    push_nibble(unsigned(n & 0b11) << 2);
                }
            }
        }
    };

    constexpr int triangles_per_range = 8192;
    const int     num_ranges          = (m_orig_size_indices + triangles_per_range - 1) / triangles_per_range;
    std::vector<RangeSerializer> ranges(num_ranges, RangeSerializer { *this });
    tbb::parallel_for(tbb::blocked_range<int>(0, num_ranges, 1), [&](const tbb::blocked_range<int> &range) {
        for (int range_idx = range.begin(); range_idx < range.end(); ++range_idx) {
            RangeSerializer &out = ranges[range_idx];
            const int        end = std::min(m_orig_size_indices, (range_idx + 1) * triangles_per_range);
            for (int i = range_idx * triangles_per_range; i < end; ++i)
                if (const Triangle &tr = m_triangles[i]; tr.is_split() || tr.get_state() != EnforcerBlockerType::NONE) {
                    // Store index of the first bit assigned to ith triangle.
                    out.triangles_to_split.emplace_back(i, int(out.num_bits));
                    // out the triangle bits.
                    out.serialize(i);
                }
        }
    });

    TriangleSplittingData data;
    std::vector<size_t>   triangle_offsets(num_ranges + 1, 0);
    std::vector<size_t>   bit_offsets(num_ranges + 1, 0);
    for (int i = 0; i < num_ranges; ++i) {
        triangle_offsets[i + 1] = triangle_offsets[i] + ranges[i].triangles_to_split.size();
        bit_offsets[i + 1]      = bit_offsets[i] + ranges[i].num_bits;
        for (size_t state = 0; state < ranges[i].used_states.size(); ++state)
            if (ranges[i].used_states[state])
                data.used_states[state] = true;
    }

    // Sized exactly, as the data may be stored onto Undo / Redo stack, thus conserve memory.
    data.triangles_to_split.resize(triangle_offsets.back());
    tbb::parallel_for(tbb::blocked_range<int>(0, num_ranges, 1), [&](const tbb::blocked_range<int> &range) {
        for (int range_idx = range.begin(); range_idx < range.end(); ++range_idx) {
            size_t out_idx = triangle_offsets[range_idx];
            for (const TriangleBitStreamMapping &mapping : ranges[range_idx].triangles_to_split)
                data.triangles_to_split[out_idx++] = TriangleBitStreamMapping(mapping.triangle_idx, mapping.bitstream_start_idx + int(bit_offsets[range_idx]));
        }
    });

    data.bitstream.assign(bit_offsets.back(), false);
    for_each_bit_block(data.bitstream.size(), [&](size_t begin, size_t end) {
        size_t range_idx = size_t(std::upper_bound(bit_offsets.begin(), bit_offsets.end(), begin) - bit_offsets.begin()) - 1;
        for (size_t bit = begin; bit < end; ++range_idx) {
            const std::vector<uint64_t> &words     = ranges[range_idx].words;
            const size_t                 first_bit = bit_offsets[range_idx];
            for (const size_t range_end = std::min(end, bit_offsets[range_idx + 1]); bit < range_end; ++bit)
                if ((words[(bit - first_bit) / 64] >> ((bit - first_bit) % 64)) & 1)
                    data.bitstream[bit] = true;
        }
    });
    return data;
}

std::vector<EnforcerBlockerType> TriangleSelector::extract_used_facet_states(const TriangleSplittingData &data)
{
    std::vector<EnforcerBlockerType> states;
    states.reserve(data.used_states.size());
    for (size_t state = 0; state < data.used_states.size(); ++state)
        if (data.used_states[state])
            states.emplace_back(static_cast<EnforcerBlockerType>(state));
    return states;
}

void TriangleSelector::deserialize(const TriangleSplittingData& data,
                                   bool                         needs_reset,
                                   EnforcerBlockerType          max_ebt,
                                   EnforcerBlockerType          to_delete_filament,
                                   EnforcerBlockerType          replace_filament,
                                   const EnforcerBlockerStateMap* state_map)
{
    if (needs_reset)
        reset(); // dump any current state
    for (auto [triangle_id, ibit] : data.triangles_to_split) {
        if (triangle_id < 0 || triangle_id >= int(m_triangles.size())) {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << "array bound:error:triangle_id >= int(m_triangles.size())";
            return;
        }
    }
    // Reserve number of triangles as if each triangle was saved with 4 bits.
    // With MMU painting this estimate may be somehow low, but better than nothing.
    m_triangles.reserve(std::max(m_mesh.its.indices.size(), data.bitstream.size() / 4));
    // Number of triangles is twice the number of vertices on a large manifold mesh of genus zero.
    // Here the triangles count account for both the nodes and leaves, thus the following line may overestimate.
    m_vertices.reserve(std::max(m_mesh.its.vertices.size(), m_triangles.size() / 2));

    // Depth-first queue of a source mesh triangle and its childern.
    // kept outside of the loop to avoid re-allocating inside the loop.
    std::vector<DeserializeParent> parents;

    for (auto [triangle_id, ibit] : data.triangles_to_split)
        deserialize_root(data, triangle_id, ibit, max_ebt, to_delete_filament, replace_filament, state_map, parents);
}

void TriangleSelector::deserialize_root(const TriangleSplittingData    &data,
                                        const int                       triangle_id,
                                        int                             ibit,
                                        const EnforcerBlockerType       max_ebt,
                                        const EnforcerBlockerType       to_delete_filament,
                                        const EnforcerBlockerType       replace_filament,
                                        const EnforcerBlockerStateMap  *state_map,
                                        std::vector<DeserializeParent> &parents)
{
    assert(triangle_id < int(m_triangles.size()));
    // A truncated stream (damaged 3MF, malformed network message) reads as unpainted leaves,
    // which completes the pending splits instead of reading past the end.
    auto next_nibble = [&data, &ibit]() {
        int n = 0;
        if (ibit < 0 || size_t(ibit) + 4 > data.bitstream.size())
            return n;
        for (int i = 0; i < 4; ++ i)
            n |= data.bitstream[ibit ++] << i;
        return n;
    };

    parents.clear();
    while (true) {
        // Read next triangle info.
        int code = next_nibble();
        int num_of_split_sides = code & 0b11;
        int num_of_children = num_of_split_sides == 0 ? 0 : num_of_split_sides + 1;
        bool is_split = num_of_children != 0;
        // Only valid if not is_split. Value of the second nibble was subtracted by 3, so it is added back.
        // auto state = is_split ? EnforcerBlockerType::NONE : EnforcerBlockerType((code & 0b1100) == 0b1100 ? next_nibble() + 3 : code >> 2);
        auto state = EnforcerBlockerType::NONE;
        //// BBS
        //if (state > max_ebt)
        //    state = EnforcerBlockerType::NONE;

        if (!is_split) {
            if ((code & 0b1100) == 0b1100) {
                int next_code = next_nibble();
                int num       = 0;
                while (next_code == 0b1111) {
                    num++;
                    next_code = next_nibble();
                }
                state = EnforcerBlockerType(next_code + 15 * num + 3); // old:next_nibble() + 3;
            } else {
                state = EnforcerBlockerType(code >> 2);
            }
        }

        if (state_map != nullptr && state != EnforcerBlockerType::NONE) {
            const size_t state_idx = static_cast<size_t>(state);
            state = state_idx < state_map->size() ? (*state_map)[state_idx] : EnforcerBlockerType::NONE;
        } else {
            if (state == to_delete_filament)
                state = replace_filament;
            else if (to_delete_filament != EnforcerBlockerType::NONE && state != EnforcerBlockerType::NONE) {
                state = state > to_delete_filament ? EnforcerBlockerType((int) state - 1) : state;
            }
        }

        if (state > max_ebt) {
            assert(false);
            state = EnforcerBlockerType::NONE;
        }

        // Only valid if is_split.
        int special_side = code >> 2;

        // Take care of the first iteration separately, so handling of the others is simpler.
        if (parents.empty()) {
            if (is_split) {
                // root is split, add it into list of parents and split it.
                // then go to the next.
                Vec3i32 neighbors = m_neighbors[triangle_id];
                parents.push_back({triangle_id, neighbors, 0, num_of_children});
                m_triangles[triangle_id].set_division(num_of_split_sides, special_side);
                perform_split(triangle_id, neighbors, EnforcerBlockerType::NONE);
                continue;
            } else {
                // root is not split. just set the state and that's it.
                m_triangles[triangle_id].set_state(state);
                break;
            }
        }

        // This is not the first iteration. This triangle is a child of last seen parent.
        assert(! parents.empty());
        assert(parents.back().processed_children < parents.back().total_children);

        if (DeserializeParent& last = parents.back();  is_split) {
            // split the triangle and save it as parent of the next ones.
            const Triangle &tr = m_triangles[last.facet_id];
            int   child_idx = last.total_children - last.processed_children - 1;
            Vec3i32 neighbors = this->child_neighbors(tr, last.neighbors, child_idx);
            int this_idx = tr.children[child_idx];
            m_triangles[this_idx].set_division(num_of_split_sides, special_side);
            perform_split(this_idx, neighbors, EnforcerBlockerType::NONE);
            parents.push_back({this_idx, neighbors, 0, num_of_children});
        } else {
            // this triangle belongs to last split one
            int child_idx = last.total_children - last.processed_children - 1;
            m_triangles[m_triangles[last.facet_id].children[child_idx]].set_state(state);
            ++last.processed_children;
        }

        // If all children of the past parent triangle are claimed, move to grandparent.
        while (parents.back().processed_children == parents.back().total_children) {
            parents.pop_back();

            if (parents.empty())
                break;

            // And increment the grandparent children counter, because
            // we have just finished that branch and got back here.
            ++parents.back().processed_children;
        }

        // In case we popped back the root, we should be done.
        if (parents.empty())
            break;
    }
}

// Does the live tree under facet_idx equal the tree stored at bit ibit? Advances ibit past the stored tree.
bool TriangleSelector::tree_matches(const int facet_idx, const std::vector<bool> &bitstream, size_t &ibit, const size_t end, const EnforcerBlockerType max_ebt) const
{
    auto next_nibble = [&bitstream, &ibit, end]() {
        if (ibit + 4 > end)
            return -1;
        int n = 0;
        for (int i = 0; i < 4; ++i)
            n |= int(bitstream[ibit++]) << i;
        return n;
    };

    const Triangle &tr   = m_triangles[facet_idx];
    const int       code = next_nibble();
    if (code < 0)
        return false;
    const int split_sides = code & 0b11;
    if (split_sides != tr.number_of_split_sides())
        return false;
    if (split_sides != 0) {
        if ((code >> 2) != tr.special_side())
            return false;
        for (int child_idx = split_sides; child_idx >= 0; --child_idx)
            if (!tree_matches(tr.children[child_idx], bitstream, ibit, end, max_ebt))
                return false;
        return true;
    }

    int state = code >> 2;
    if (state == 3) {
        int extension = next_nibble();
        for (; extension == 0b1111; extension = next_nibble())
            state += 15;
        if (extension < 0)
            return false;
        state += extension;
    }
    // deserialize() drops the states it was told not to accept.
    if (state > int(max_ebt))
        state = int(EnforcerBlockerType::NONE);
    return int(tr.get_state()) == state;
}

bool TriangleSelector::restore(const TriangleSplittingData &data, const EnforcerBlockerType max_ebt)
{
    const std::vector<TriangleBitStreamMapping> &mapping  = data.triangles_to_split;
    const size_t                                 num_bits = data.bitstream.size();

    // Only well formed data can be compared tree by tree.
    bool well_formed = num_bits <= size_t(std::numeric_limits<int>::max());
    for (size_t i = 0; i < mapping.size() && well_formed; ++i) {
        const TriangleBitStreamMapping &m = mapping[i];
        well_formed = m.triangle_idx >= 0 && m.triangle_idx < m_orig_size_indices && m.bitstream_start_idx >= 0 && size_t(m.bitstream_start_idx) < num_bits &&
                      (i == 0 || (mapping[i - 1].triangle_idx < m.triangle_idx && mapping[i - 1].bitstream_start_idx < m.bitstream_start_idx));
    }

    std::vector<uint8_t> differs;
    std::atomic<int>     num_different{0};
    if (well_formed) {
        // The flags have to be cleared before a tree is compared or removed: selected triangles are tracked by root.
        seed_fill_unselect_all_triangles();
        differs.assign(m_orig_size_indices, 0);
        tbb::parallel_for(tbb::blocked_range<int>(0, m_orig_size_indices, 4096), [&](const tbb::blocked_range<int> &range) {
            auto it = std::lower_bound(mapping.begin(), mapping.end(), range.begin(),
                                       [](const TriangleBitStreamMapping &m, const int idx) { return m.triangle_idx < idx; });
            int  num_different_in_range = 0;
            for (int i = range.begin(); i < range.end(); ++i) {
                bool matches;
                if (it != mapping.end() && it->triangle_idx == i) {
                    size_t       ibit = size_t(it->bitstream_start_idx);
                    const size_t end  = ++it == mapping.end() ? num_bits : size_t(it->bitstream_start_idx);
                    matches           = tree_matches(i, data.bitstream, ibit, end, max_ebt);
                } else {
                    // Roots that are not stored are unsplit and not painted.
                    matches = !m_triangles[i].is_split() && m_triangles[i].get_state() == EnforcerBlockerType::NONE;
                }
                if (!matches) {
                    differs[i] = 1;
                    ++num_different_in_range;
                }
            }
            num_different += num_different_in_range;
        });
    }

    // Replacing most of the trees one by one is no faster than starting over.
    if (!well_formed || num_different > m_orig_size_indices / 2) {
        this->deserialize(data, true, max_ebt);
        return false;
    }
    if (num_different == 0)
        return true;

    // Remove all the outdated trees before building any, so that a new tree never shares midpoints with an outdated one.
    for (int i = 0; i < m_orig_size_indices; ++i)
        if (differs[i]) {
            undivide_triangle(i);
            m_triangles[i].set_state(EnforcerBlockerType::NONE);
        }

    std::vector<DeserializeParent> parents;
    for (const TriangleBitStreamMapping &m : mapping)
        if (differs[m.triangle_idx])
            deserialize_root(data, m.triangle_idx, m.bitstream_start_idx, max_ebt, EnforcerBlockerType::NONE, EnforcerBlockerType::NONE, nullptr, parents);

    for (int i = 0; i < m_orig_size_indices; ++i)
        if (differs[i])
            on_triangle_painted(i);

    if (2 * m_invalid_triangles > int(m_triangles.size()))
        garbage_collect();
    return true;
}

void TriangleSelector::TriangleSplittingData::update_used_states(const size_t bitstream_start_idx) {
    assert(bitstream_start_idx < this->bitstream.size());
    assert(!this->bitstream.empty() && this->bitstream.size() != bitstream_start_idx);
    assert((this->bitstream.size() - bitstream_start_idx) % 4 == 0);

    if (this->bitstream.empty() || this->bitstream.size() == bitstream_start_idx)
        return;

    size_t nibble_idx = bitstream_start_idx;

    auto read_next_nibble = [&data_bitstream = std::as_const(this->bitstream), &nibble_idx]() -> uint8_t {
        uint8_t code = 0;
        if (nibble_idx + 4 > data_bitstream.size()) {
            nibble_idx = data_bitstream.size();
            return code;
        }
        for (size_t bit_idx = 0; bit_idx < 4; ++bit_idx)
            code |= data_bitstream[nibble_idx++] << bit_idx;
        return code;
    };

    while (nibble_idx < this->bitstream.size()) {
        const uint8_t code = read_next_nibble();

        if (const bool is_split = (code & 0b11) != 0; is_split)
            continue;

        size_t facet_state = code >> 2;
        if ((code & 0b1100) == 0b1100) {
            size_t extension_count = 0;
            size_t next_code = read_next_nibble();
            while (next_code == 0b1111) {
                ++extension_count;
                next_code = read_next_nibble();
            }
            facet_state = next_code + 15 * extension_count + 3;
        }
        assert(facet_state < this->used_states.size());
        if (facet_state >= this->used_states.size())
            continue;

        this->used_states[facet_state] = true;
    }
}

// Lightweight variant of deserialization, which only tests whether a face of test_state exists.
bool TriangleSelector::has_facets(const TriangleSplittingData &data, const EnforcerBlockerType test_state) {
    // Depth-first queue of a number of unvisited children.
    // Kept outside of the loop to avoid re-allocating inside the loop.
    std::vector<int> parents_children;
    parents_children.reserve(64);

    for (const TriangleBitStreamMapping &triangle_id_and_ibit : data.triangles_to_split) {
        int ibit = triangle_id_and_ibit.bitstream_start_idx;
        // A truncated stream reads as unpainted leaves, see deserialize_root().
        auto next_nibble = [&data, &ibit = ibit]() {
            int n = 0;
            if (ibit < 0 || size_t(ibit) + 4 > data.bitstream.size())
                return n;
            for (int i = 0; i < 4; ++ i)
                n |= data.bitstream[ibit ++] << i;
            return n;
        };
        // < 0 -> negative of a number of children
        // >= 0 -> state
        auto num_children_or_state = [&next_nibble]() -> int {
            int code               = next_nibble();
            int num_of_split_sides = code & 0b11;
            if (num_of_split_sides != 0)
                return - num_of_split_sides - 1;

            if ((code & 0b1100) != 0b1100)
                return code >> 2;

            int extension_count = 0;
            int next_code = next_nibble();
            while (next_code == 0b1111) {
                ++extension_count;
                next_code = next_nibble();
            }
            return next_code + 15 * extension_count + 3;
        };

        int state = num_children_or_state();
        if (state < 0) {
            // Root is split.
            parents_children.clear();
            parents_children.emplace_back(- state);
            do {
                if (-- parents_children.back() >= 0) {
                    int state = num_children_or_state();
                    if (state < 0)
                        // Child is split.
                        parents_children.emplace_back(- state);
                    else if (state == int(test_state))
                        // Child is not split and a face of test_state was found.
                        return true;
                } else
                    parents_children.pop_back();
            } while (! parents_children.empty());
        } else if (state == int(test_state))
            // Root is not split and a face of test_state was found.
            return true;
    }

    return false;
}

void TriangleSelector::seed_fill_unselect_all_triangles()
{
    if (!m_seed_fill_roots.empty())
        ++m_seed_fill_revision;
    for (int facet_idx : m_seed_fill_roots) {
        clear_seed_fill_recursive(facet_idx);
        m_seed_fill_root_flags[facet_idx] = false;
    }
    m_seed_fill_roots.clear();
}

void TriangleSelector::seed_fill_apply_on_triangles(EnforcerBlockerType new_state)
{
    if (!m_seed_fill_roots.empty())
        ++m_seed_fill_revision;
    for (int facet_idx : m_seed_fill_roots) {
        apply_seed_fill_recursive(facet_idx, new_state);
        remove_useless_children(facet_idx);
        on_triangle_painted(facet_idx);
    }
}

void TriangleSelector::select_by_seed_fill(int facet_idx)
{
    m_triangles[facet_idx].select_by_seed_fill();
    ++m_seed_fill_revision;
    const int root = m_triangles[facet_idx].source_triangle;
    m_seed_fill_root_flags.resize(m_orig_size_indices, false);
    if (!m_seed_fill_root_flags[root]) {
        m_seed_fill_root_flags[root] = true;
        m_seed_fill_roots.push_back(root);
    }
}

void TriangleSelector::clear_seed_fill_recursive(int facet_idx)
{
    Triangle& triangle = m_triangles[facet_idx];
    // A selected leaf can subsequently become a parent during brush painting.
    // Clear its hidden flag before it can become a leaf again after merging.
    triangle.m_selected_by_seed_fill = false;
    if (triangle.is_split()) {
        for (int i = 0; i <= triangle.number_of_split_sides(); ++i)
            clear_seed_fill_recursive(triangle.children[i]);
    }
}

void TriangleSelector::apply_seed_fill_recursive(int facet_idx, EnforcerBlockerType new_state)
{
    Triangle& triangle = m_triangles[facet_idx];
    if (triangle.is_split()) {
        for (int i = 0; i <= triangle.number_of_split_sides(); ++i)
            apply_seed_fill_recursive(triangle.children[i], new_state);
    } else if (triangle.is_selected_by_seed_fill() && may_replace_state(triangle.get_state()))
        triangle.set_state(new_state);
}

TriangleSelector::Cursor::Cursor(const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_)
    : source{source_}, trafo{trafo_.cast<float>()}, clipping_plane{clipping_plane_}
{
    Vec3d sf = Geometry::Transformation(trafo_).get_scaling_factor();
    this->radius_world = radius_world;
    if (is_approx(sf(0), sf(1)) && is_approx(sf(1), sf(2))) {
        radius          = float(radius_world / sf(0));
        radius_sqr      = float(Slic3r::sqr(radius_world / sf(0)));
        world_to_mesh   = float(1. / sf(0));
        uniform_scaling = true;
    } else {
        // In case that the transformation is non-uniform, all checks whether
        // something is inside the cursor should be done in world coords.
        // First transform source in world coords and remember that we did this.
        source          = trafo * source;
        uniform_scaling = false;
        radius          = radius_world;
        radius_sqr      = Slic3r::sqr(radius_world);
        world_to_mesh   = float(3. / (sf(0) + sf(1) + sf(2)));
        trafo_normal    = trafo.linear().inverse().transpose();
    }
}

TriangleSelector::SinglePointCursor::SinglePointCursor(const Vec3f& center_, const Vec3f& source_, float radius_world, const Transform3d& trafo_, const ClippingPlane &clipping_plane_)
    : center{center_}, Cursor(source_, radius_world, trafo_, clipping_plane_)
{
    // In case that the transformation is non-uniform, all checks whether
    // something is inside the cursor should be done in world coords.
    // Because of the center is transformed.
    if (!uniform_scaling)
        center = trafo * center;

    // Calculate dir, in whatever coords is appropriate.
    dir = (center - source).normalized();
}

TriangleSelector::DoublePointCursor::DoublePointCursor(const Vec3f &first_center_, const Vec3f &second_center_, const Vec3f &source_, float radius_world, const Transform3d &trafo_, const ClippingPlane &clipping_plane_)
    : first_center{first_center_}, second_center{second_center_}, Cursor(source_, radius_world, trafo_, clipping_plane_)
{
    if (!uniform_scaling) {
        first_center  = trafo * first_center_;
        second_center = trafo * second_center_;
    }

    // Calculate dir, in whatever coords is appropriate.
    dir = (first_center - source).normalized();
}

// Returns true if clipping plane is not active or if the point not clipped by clipping plane.
inline static bool is_mesh_point_not_clipped(const Vec3f &point, const TriangleSelector::ClippingPlane &clipping_plane)
{
    return !clipping_plane.is_active() || !clipping_plane.is_mesh_point_clipped(point);
}

// Is a point (in mesh coords) inside a Sphere cursor?
bool TriangleSelector::Sphere::is_mesh_point_inside(const Vec3f &point) const
{
    const Vec3f transformed_point = uniform_scaling ? point : Vec3f(trafo * point);
    if ((center - transformed_point).squaredNorm() < radius_sqr)
        return is_mesh_point_not_clipped(point, clipping_plane);

    return false;
}

// Is a point (in mesh coords) inside a Circle cursor?
bool TriangleSelector::Circle::is_mesh_point_inside(const Vec3f &point) const
{
    const Vec3f transformed_point = uniform_scaling ? point : Vec3f(trafo * point);
    const Vec3f diff              = center - transformed_point;

    if ((diff - diff.dot(dir) * dir).squaredNorm() < radius_sqr)
        return is_mesh_point_not_clipped(point, clipping_plane);

    return false;
}

// Is a point (in mesh coords) inside a Capsule3D cursor?
bool TriangleSelector::Capsule3D::is_mesh_point_inside(const Vec3f &point) const
{
    const Vec3f transformed_point  = uniform_scaling ? point : Vec3f(trafo * point);
    const Vec3f first_center_diff  = this->first_center - transformed_point;
    const Vec3f second_center_diff = this->second_center - transformed_point;
    if (first_center_diff.squaredNorm() < this->radius_sqr || second_center_diff.squaredNorm() < this->radius_sqr)
        return is_mesh_point_not_clipped(point, clipping_plane);

    // First, check if the point pt is laying between planes defined by first_center and second_center.
    // Then check if it is inside the cylinder between first_center and second_center.
    const Vec3f centers_diff = this->second_center - this->first_center;
    if (first_center_diff.dot(centers_diff) <= 0.f && second_center_diff.dot(centers_diff) >= 0.f && (first_center_diff.cross(centers_diff).norm() / centers_diff.norm()) <= this->radius)
        return is_mesh_point_not_clipped(point, clipping_plane);

    return false;
}

// Is a point (in mesh coords) inside a Capsule2D cursor?
bool TriangleSelector::Capsule2D::is_mesh_point_inside(const Vec3f &point) const
{
    const Vec3f transformed_point           = uniform_scaling ? point : Vec3f(trafo * point);
    const Vec3f first_center_diff           = this->first_center - transformed_point;
    const Vec3f first_center_diff_projected = first_center_diff - first_center_diff.dot(this->dir) * this->dir;
    if (first_center_diff_projected.squaredNorm() < this->radius_sqr)
        return is_mesh_point_not_clipped(point, clipping_plane);

    const Vec3f second_center_diff           = this->second_center - transformed_point;
    const Vec3f second_center_diff_projected = second_center_diff - second_center_diff.dot(this->dir) * this->dir;
    if (second_center_diff_projected.squaredNorm() < this->radius_sqr)
        return is_mesh_point_not_clipped(point, clipping_plane);

    const Vec3f centers_diff           = this->second_center - this->first_center;
    const Vec3f centers_diff_projected = centers_diff - centers_diff.dot(this->dir) * this->dir;

    // First, check if the point is laying between first_center and second_center.
    if (first_center_diff_projected.dot(centers_diff_projected) <= 0.f && second_center_diff_projected.dot(centers_diff_projected) >= 0.f) {
        // Vector in the direction of line |AD| of the rectangle that intersects the circle with the center in first_center.
        const Vec3f rectangle_da_dir              = centers_diff.cross(this->dir);
        // Vector pointing from first_center to the point 'A' of the rectangle.
        const Vec3f first_center_rectangle_a_diff = rectangle_da_dir.normalized() * this->radius;
        const Vec3f rectangle_a                   = this->first_center - first_center_rectangle_a_diff;
        const Vec3f rectangle_d                   = this->first_center + first_center_rectangle_a_diff;
        // Now check if the point is laying inside the rectangle between circles with centers in first_center and second_center.
        if ((rectangle_a - transformed_point).dot(rectangle_da_dir) <= 0.f && (rectangle_d - transformed_point).dot(rectangle_da_dir) >= 0.f)
            return is_mesh_point_not_clipped(point, clipping_plane);
    }

    return false;
}

// p1, p2, p3 are in mesh coords!
static bool is_circle_pointer_inside_triangle(const Vec3f &p1_, const Vec3f &p2_, const Vec3f &p3_, const Vec3f &center, const Vec3f &dir, const bool uniform_scaling, const Transform3f &trafo) {
    const Vec3f& q1 = center + dir;
    const Vec3f& q2 = center - dir;

    auto signed_volume_sign = [](const Vec3f& a, const Vec3f& b,
                                 const Vec3f& c, const Vec3f& d) -> bool {
        return ((b-a).cross(c-a)).dot(d-a) > 0.;
    };

    // In case the object is non-uniformly scaled, do the check in world coords.
    const Vec3f& p1 = uniform_scaling ? p1_ : Vec3f(trafo * p1_);
    const Vec3f& p2 = uniform_scaling ? p2_ : Vec3f(trafo * p2_);
    const Vec3f& p3 = uniform_scaling ? p3_ : Vec3f(trafo * p3_);

    if (signed_volume_sign(q1,p1,p2,p3) == signed_volume_sign(q2,p1,p2,p3))
        return false;

    bool pos = signed_volume_sign(q1,q2,p1,p2);
    return signed_volume_sign(q1,q2,p2,p3) == pos && signed_volume_sign(q1,q2,p3,p1) == pos;
}

// p1, p2, p3 are in mesh coords!
bool TriangleSelector::SinglePointCursor::is_pointer_in_triangle(const Vec3f &p1_, const Vec3f &p2_, const Vec3f &p3_) const
{
    return is_circle_pointer_inside_triangle(p1_, p2_, p3_, center, dir, uniform_scaling, trafo);
}

// p1, p2, p3 are in mesh coords!
bool TriangleSelector::DoublePointCursor::is_pointer_in_triangle(const Vec3f &p1_, const Vec3f &p2_, const Vec3f &p3_) const
{
    return is_circle_pointer_inside_triangle(p1_, p2_, p3_, first_center, dir, uniform_scaling, trafo) ||
           is_circle_pointer_inside_triangle(p1_, p2_, p3_, second_center, dir, uniform_scaling, trafo);
}

bool line_plane_intersection(const Vec3f &line_a, const Vec3f &line_b, const Vec3f &plane_origin, const Vec3f &plane_normal, Vec3f &out_intersection)
{
    Vec3f line_dir      = line_b - line_a;
    float t_denominator = plane_normal.dot(line_dir);
    if (t_denominator == 0.f)
        return false;

    // Compute 'd' in plane equation by using some point (origin) on the plane
    float plane_d = plane_normal.dot(plane_origin);
    if (float t = (plane_d - plane_normal.dot(line_a)) / t_denominator; t >= 0.f && t <= 1.f) {
        out_intersection = line_a + t * line_dir;
        return true;
    }

    return false;
}

bool TriangleSelector::Capsule3D::is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const
{
    std::array<Vec3f, 3> pts;
    for (int i = 0; i < 3; ++i) {
        pts[i] = vertices[tr.verts_idxs[i]].v;
        if (!this->uniform_scaling)
            pts[i] = this->trafo * pts[i];
    }

    for (int side = 0; side < 3; ++side) {
        const Vec3f &edge_a = pts[side];
        const Vec3f &edge_b = pts[side < 2 ? side + 1 : 0];
        if (test_line_inside_capsule(edge_a, edge_b, this->first_center, this->second_center, this->radius))
            return true;
    }

    return false;
}

// Is edge inside cursor?
bool TriangleSelector::Capsule2D::is_edge_inside_cursor(const Triangle &tr, const std::vector<Vertex> &vertices) const
{
    std::array<Vec3f, 3> pts;
    for (int i = 0; i < 3; ++i) {
        pts[i] = vertices[tr.verts_idxs[i]].v;
        if (!this->uniform_scaling)
            pts[i] = this->trafo * pts[i];
    }

    const Vec3f centers_diff                  = this->second_center - this->first_center;
    // Vector in the direction of line |AD| of the rectangle that intersects the circle with the center in first_center.
    const Vec3f rectangle_da_dir              = centers_diff.cross(this->dir);
    // Vector pointing from first_center to the point 'A' of the rectangle.
    const Vec3f first_center_rectangle_a_diff = rectangle_da_dir.normalized() * this->radius;
    const Vec3f rectangle_a                   = this->first_center - first_center_rectangle_a_diff;
    const Vec3f rectangle_d                   = this->first_center + first_center_rectangle_a_diff;

    auto edge_inside_rectangle = [&self = std::as_const(*this), &centers_diff](const Vec3f &edge_a, const Vec3f &edge_b, const Vec3f &plane_origin, const Vec3f &plane_normal) -> bool {
        Vec3f intersection(-1.f, -1.f, -1.f);
        if (line_plane_intersection(edge_a, edge_b, plane_origin, plane_normal, intersection)) {
            // Now check if the intersection point is inside the rectangle. That means it is between 'first_center' and 'second_center', resp. between 'A' and 'B'.
            if (self.first_center.dot(centers_diff) <= intersection.dot(centers_diff) && intersection.dot(centers_diff) <= self.second_center.dot(centers_diff))
                return true;
        }
        return false;
    };

    for (int side = 0; side < 3; ++side) {
        const Vec3f &edge_a     = pts[side];
        const Vec3f &edge_b     = pts[side < 2 ? side + 1 : 0];
        const Vec3f  edge_dir   = edge_b - edge_a;
        const Vec3f  edge_dir_n = edge_dir.normalized();

        float t1      = (this->first_center - edge_a).dot(edge_dir_n);
        float t2      = (this->second_center - edge_a).dot(edge_dir_n);
        Vec3f vector1 = edge_a + t1 * edge_dir_n - this->first_center;
        Vec3f vector2 = edge_a + t2 * edge_dir_n - this->second_center;

        // Vectors vector1 and vector2 are 3D vector from centers to the intersections. What we want to
        // measure is length of its projection onto plane perpendicular to dir.
        if (float dist = vector1.squaredNorm() - std::pow(vector1.dot(this->dir), 2.f); dist < this->radius_sqr && t1 >= 0.f && t1 <= edge_dir.norm())
            return true;

        if (float dist = vector2.squaredNorm() - std::pow(vector2.dot(this->dir), 2.f); dist < this->radius_sqr && t2 >= 0.f && t2 <= edge_dir.norm())
            return true;

        // Check if the edge is passing through the rectangle between first_center and second_center.
        if (edge_inside_rectangle(edge_a, edge_b, rectangle_a, (rectangle_d - rectangle_a)) || edge_inside_rectangle(edge_a, edge_b, rectangle_d, (rectangle_a - rectangle_d)))
            return true;
    }

    return false;
}

static bool segments_intersect_projection(const Vec3f& p1, const Vec3f& p2, const Vec3f& p3, const Vec3f& p4,
                                          const std::pair<int, int>& projection, bool include_endpoints = true)
{
    auto cross_2d = [](float ax, float ay, float bx, float by) { return ax * by - ay * bx; };
    const auto [u_axis, v_axis] = projection;
    const float u1 = p1(u_axis), v1 = p1(v_axis);
    const float u2 = p2(u_axis), v2 = p2(v_axis);
    const float u3 = p3(u_axis), v3 = p3(v_axis);
    const float u4 = p4(u_axis), v4 = p4(v_axis);
    const float ru = u2 - u1, rv = v2 - v1;
    const float su = u4 - u3, sv = v4 - v3;
    const float denominator = cross_2d(ru, rv, su, sv);
    if (std::abs(denominator) < 1e-10f)
        return false;

    const float dpu = u3 - u1, dpv = v3 - v1;
    const float t1 = cross_2d(dpu, dpv, su, sv) / denominator;
    const float t2 = cross_2d(dpu, dpv, ru, rv) / denominator;
    if (include_endpoints)
        return 0.f <= t1 && t1 <= 1.f && 0.f <= t2 && t2 <= 1.f;

    constexpr float endpoint_tolerance = 1e-5f;
    return endpoint_tolerance < t1 && t1 < 1.f - endpoint_tolerance && endpoint_tolerance < t2 && t2 < 1.f - endpoint_tolerance;
}

// A cursor shaped like one painted source triangle. It projects nearby target
// edges onto the source triangle so partial facet painting can be recreated.
class TriangleCursor : public TriangleSelector::SinglePointCursor
{
public:
    TriangleCursor() = delete;
    TriangleCursor(const Vec3f& center, const Vec3f& source, float radius, const std::array<const Vec3f, 3>& vertices)
        : TriangleSelector::SinglePointCursor(center, source, radius, Transform3d::Identity(), TriangleSelector::ClippingPlane())
        , barycentric_(vertices[0], vertices[1], vertices[2])
    {}

    static std::unique_ptr<Cursor> build_cursor(const TriangleSelector&           selector,
                                                const TriangleSelector::Triangle& triangle,
                                                const Vec3f&                      normal)
    {
        const Vec3f& p0 = selector.m_vertices[triangle.verts_idxs[0]].v;
        const Vec3f& p1 = selector.m_vertices[triangle.verts_idxs[1]].v;
        const Vec3f& p2 = selector.m_vertices[triangle.verts_idxs[2]].v;
        const Vec3f center = (p0 + p1 + p2) / 3.f;
        const float radius = std::max(std::min({point_to_line_distance(center, p0, p1), point_to_line_distance(center, p0, p2),
                                                point_to_line_distance(center, p1, p2)}),
                                      0.1f);
        return std::make_unique<TriangleCursor>(center, center + normal, radius, std::array<const Vec3f, 3>{p0, p1, p2});
    }

    bool is_mesh_point_inside(const Vec3f& point) const override { return barycentric_.is_point_inside_triangle(point, tolerance); }

    bool is_edge_inside_cursor(const TriangleSelector::Triangle& triangle,
                               const std::vector<TriangleSelector::Vertex>& vertices) const override
    {
        std::array<Vec3f, 3> projected_points;
        std::array<float, 3> distances;
        for (int i = 0; i < 3; ++i) {
            Vec3f point = vertices[triangle.verts_idxs[i]].v;
            if (!uniform_scaling)
                point = trafo * point;

            const Vec3f difference = point - center;
            distances[i] = difference.dot(dir);
            projected_points[i] = point - distances[i] * dir;
        }

        for (int side = 0; side < 3; ++side) {
            const int index_a = side;
            const int index_b = side < 2 ? side + 1 : 0;
            const float distance_a = distances[index_a];
            const float distance_b = distances[index_b];
            if ((distance_a > tolerance && distance_b > tolerance) || (distance_a < -tolerance && distance_b < -tolerance))
                continue;

            Vec3f point_a = projected_points[index_a];
            Vec3f point_b = projected_points[index_b];
            if (std::abs(distance_a) > tolerance)
                point_a = (tolerance - distance_b) / (distance_a - distance_b) *
                              (projected_points[index_a] - projected_points[index_b]) +
                          projected_points[index_b];
            if (std::abs(distance_b) > tolerance)
                point_b = (tolerance - distance_a) / (distance_b - distance_a) *
                              (projected_points[index_b] - projected_points[index_a]) +
                          projected_points[index_a];

            if (barycentric_.is_point_inside_triangle(point_a, tolerance) || barycentric_.is_point_inside_triangle(point_b, tolerance))
                return true;

            const Vec3f barycentric_a = barycentric_.calc(point_a);
            const Vec3f barycentric_b = barycentric_.calc(point_b);
            const Vec3f corner_0{1.f, 0.f, 0.f};
            const Vec3f corner_1{0.f, 1.f, 0.f};
            const Vec3f corner_2{0.f, 0.f, 1.f};
            constexpr std::pair<int, int> projection{0, 1};
            if (segments_intersect_projection(barycentric_a, barycentric_b, corner_0, corner_1, projection) ||
                segments_intersect_projection(barycentric_a, barycentric_b, corner_0, corner_2, projection) ||
                segments_intersect_projection(barycentric_a, barycentric_b, corner_1, corner_2, projection))
                return true;
        }

        return false;
    }

    bool is_facet_visible(int, const std::vector<Vec3f>&) const override
    {
        // Remapping visits each matching face through the AABB tree. Do not let
        // brush propagation paint adjacent faces that have not passed that check.
        return false;
    }

    static bool normals_match(const Vec3f& facet_normal, const Vec3f& camera_direction)
    {
        const float cosine = -facet_normal.dot(camera_direction);
        return std::clamp(cosine, 0.f, 1.f) >= facet_angle_limit;
    }

    static constexpr float tolerance = 0.01f;

private:
    static float point_to_line_distance(const Vec3f& point, const Vec3f& line_a, const Vec3f& line_b)
    {
        return Eigen::ParametrizedLine<float, 3>::Through(line_a, line_b).distance(point);
    }

    const Barycentric barycentric_;
    static const double facet_angle_limit;
};

const double TriangleCursor::facet_angle_limit = std::cos(Geometry::deg2rad(5.0));

TriangleSelector::TriangleSplittingData TriangleSelector::remap_painting_after_simplification(const indexed_triangle_set&  source_its,
                                                                                              const TriangleSplittingData& source_painting,
                                                                                              const indexed_triangle_set&  target_its,
                                                                                              const std::function<void()>& throw_on_cancel)
{
    if (source_painting.bitstream.empty() || source_its.indices.empty() || target_its.indices.empty())
        return {};

    TriangleMesh     source_mesh(source_its);
    TriangleSelector source(source_mesh);
    source.deserialize(source_painting, false);

    // Include unpainted leaves too: otherwise colour would spread into unpainted areas.
    indexed_triangle_set             leaves;
    std::vector<EnforcerBlockerType> states;
    leaves.vertices.reserve(source.m_vertices.size());
    for (const Vertex& vertex : source.m_vertices)
        leaves.vertices.push_back(vertex.v);
    for (const Triangle& triangle : source.m_triangles) {
        if (triangle.valid() && !triangle.is_split()) {
            leaves.indices.emplace_back(triangle.verts_idxs[0], triangle.verts_idxs[1], triangle.verts_idxs[2]);
            states.push_back(triangle.get_state());
        }
    }
    TriangleMesh     target_mesh(target_its);
    TriangleSelector target(target_mesh);
    if (std::all_of(states.begin(), states.end(), [&](auto state) { return state == states.front(); })) {
        for (int facet = 0; facet < target.m_orig_size_indices; ++facet) {
            if (throw_on_cancel)
                throw_on_cancel();
            target.set_facet(facet, states.front());
        }
        return target.serialize();
    }

    const auto tree          = AABBTreeIndirect::build_aabb_tree_over_indexed_triangle_set(leaves.vertices, leaves.indices);
    const auto nearest_state = [&](const Vec3f& point, float* distance = nullptr) {
        size_t      hit = 0;
        Vec3f       closest;
        const float squared_distance = AABBTreeIndirect::squared_distance_to_indexed_triangle_set(leaves.vertices, leaves.indices, tree,
                                                                                                  point, hit, closest);
        if (distance)
            *distance = std::sqrt(std::max(0.f, squared_distance));
        return states[hit];
    };

    target.m_cursor = SinglePointCursor::cursor_factory(Vec3f::Zero(), Vec3f::UnitZ(), 1.f, SPHERE, Transform3d::Identity(),
                                                        ClippingPlane());
    target.set_edge_limit(0.6f);
    const auto refine = [&](int facet) {
        if (throw_on_cancel)
            throw_on_cancel();
        const Triangle& triangle = target.m_triangles[facet];
        const Vec3f     a        = target.m_vertices[triangle.verts_idxs[0]].v;
        const Vec3f     b        = target.m_vertices[triangle.verts_idxs[1]].v;
        const Vec3f     c        = target.m_vertices[triangle.verts_idxs[2]].v;
        const Vec3f     center   = (a + b + c) / 3.f;
        float           distance;
        const auto      state = nearest_state(center, &distance);
        target.m_triangles[facet].set_state(state);
        if (target.m_triangles.size() >= 4000000)
            return false;

        // Search the whole footprint rather than just its corners, so small painted
        // islands inside a large simplified face still trigger subdivision.
        const float               radius = distance + std::max({(a - center).norm(), (b - center).norm(), (c - center).norm()});
        const Eigen::AlignedBox3f bounds(center - Vec3f::Constant(radius), center + Vec3f::Constant(radius));
        bool                      different_state = false;
        AABBTreeIndirect::traverse(tree, AABBTreeIndirect::intersecting(bounds), [&](const AABBTreeIndirect::Tree3f::Node& node) {
            if (states[node.idx] != state)
                different_state = true;
            return !different_state;
        });
        return different_state;
    };
    for (int facet = 0; facet < target.m_orig_size_indices; ++facet)
        target.refine_triangle_recursive(facet, target.m_neighbors[facet], refine);
    target.garbage_collect();
    return target.serialize();
}

TriangleSelector::TriangleSplittingData TriangleSelector::remap_painting(
    const indexed_triangle_set&                                               source_its,
    const TriangleSplittingData&                                              source_painting,
    const indexed_triangle_set&                                               target_its,
    const Transform3d&                                                        target_transform,
    const std::optional<std::reference_wrapper<const TriangleSplittingData>>& existing_painting,
    const Transform3d&                                                        source_transform,
    const std::vector<uint8_t>*                                               target_face_filter,
    const std::vector<size_t>*                                                target_face_source_faces)
{
    TriangleSplittingData result;
    if (source_painting.bitstream.empty())
        return result;

    TriangleMesh source_mesh(source_its);
    TriangleSelector source_selector(source_mesh);
    source_selector.deserialize(source_painting, false);

    // Split trees refer to the original vertex order. Transform the reconstructed
    // leaves without reversing that order, including for mirrored models.
    for (Vertex& vertex : source_selector.m_vertices)
        vertex.v = (source_transform * vertex.v.cast<double>()).cast<float>();
    const Matrix3f normal_transform = source_transform.linear().inverse().transpose().cast<float>();

    std::vector<std::reference_wrapper<const Triangle>> painted_triangles;
    painted_triangles.reserve(source_selector.m_triangles.size());
    for (const Triangle& triangle : source_selector.m_triangles) {
        if (triangle.valid() && !triangle.is_split() && triangle.get_state() != EnforcerBlockerType::NONE)
            painted_triangles.emplace_back(std::cref(triangle));
    }
    if (painted_triangles.empty())
        return result;

    TriangleMesh target_mesh(target_its);
    target_mesh.transform(target_transform);
    const AABBTreeIndirect::Tree3f target_tree =
        AABBTreeIndirect::build_aabb_tree_over_indexed_triangle_set(target_mesh.its.vertices, target_mesh.its.indices);

    auto triangles_overlap = [](const Vec3f& p0, const Vec3f& p1, const Vec3f& p2, const Vec3f& t0, const Vec3f& t1,
                                const Vec3f& t2) {
        auto is_strictly_inside = [](const Vec3f& point, const Vec3f& triangle_0, const Vec3f& triangle_1, const Vec3f& triangle_2) {
            constexpr float edge_tolerance = 1e-5f;
            const Vec3f coordinates = Barycentric::calc(point, triangle_0, triangle_1, triangle_2);
            return std::all_of(begin(coordinates), end(coordinates), [edge_tolerance](float coordinate) {
                return edge_tolerance < coordinate && coordinate < 1.f - edge_tolerance;
            });
        };

        if (is_strictly_inside(t0, p0, p1, p2) || is_strictly_inside(t1, p0, p1, p2) || is_strictly_inside(t2, p0, p1, p2) ||
            is_strictly_inside(p0, t0, t1, t2) || is_strictly_inside(p1, t0, t1, t2) || is_strictly_inside(p2, t0, t1, t2))
            return true;

        // A painted subdivision may have all three vertices on its original
        // face's edges. Its centroid still lies inside that face, distinguishing
        // positive-area containment from triangles that only share an edge.
        if (is_strictly_inside((p0 + p1 + p2) / 3.f, t0, t1, t2) || is_strictly_inside((t0 + t1 + t2) / 3.f, p0, p1, p2))
            return true;

        const Vec3f               combined_normal = ((p1 - p0).cross(p2 - p0)).cwiseAbs() + ((t1 - t0).cross(t2 - t0)).cwiseAbs();
        const int dominant_axis = combined_normal.x() >= combined_normal.y() && combined_normal.x() >= combined_normal.z() ? 0 :
                                  combined_normal.y() >= combined_normal.z() ? 1 : 2;
        const std::pair<int, int> projection{(dominant_axis + 1) % 3, (dominant_axis + 2) % 3};
        const std::array<std::pair<Vec3f, Vec3f>, 3> source_edges{{{p0, p1}, {p1, p2}, {p2, p0}}};
        const std::array<std::pair<Vec3f, Vec3f>, 3> target_edges{{{t0, t1}, {t1, t2}, {t2, t0}}};
        for (const auto& source_edge : source_edges)
            for (const auto& target_edge : target_edges)
                if (segments_intersect_projection(source_edge.first, source_edge.second, target_edge.first, target_edge.second, projection,
                                                  false))
                    return true;
        return false;
    };

    TriangleSelector target_selector(target_mesh);
    if (existing_painting)
        target_selector.deserialize(existing_painting->get(), false);

    for (const std::reference_wrapper<const Triangle>& triangle_reference : painted_triangles) {
        const Triangle& triangle = triangle_reference.get();
        const Vec3f& p0 = source_selector.m_vertices[triangle.verts_idxs[0]].v;
        const Vec3f& p1 = source_selector.m_vertices[triangle.verts_idxs[1]].v;
        const Vec3f& p2 = source_selector.m_vertices[triangle.verts_idxs[2]].v;
        const Barycentric source_coordinates(p0, p1, p2);
        const Vec3f       source_normal = (normal_transform * source_selector.m_face_normals[triangle.source_triangle]).normalized();

        Eigen::AlignedBox3f paint_bounds;
        paint_bounds.extend(p0);
        paint_bounds.extend(p1);
        paint_bounds.extend(p2);
        paint_bounds.min() -= Eigen::Vector3f::Constant(TriangleCursor::tolerance);
        paint_bounds.max() += Eigen::Vector3f::Constant(TriangleCursor::tolerance);

        AABBTreeIndirect::traverse(target_tree, AABBTreeIndirect::intersecting(paint_bounds),
                                   [&](const AABBTreeIndirect::Tree3f::Node& node) {
            const size_t face_index = node.idx;
            if (face_index >= target_mesh.its.indices.size())
                return true;
            if (target_face_filter && (face_index >= target_face_filter->size() || !(*target_face_filter)[face_index]))
                return true;
            if (target_face_source_faces &&
                (face_index >= target_face_source_faces->size() || (*target_face_source_faces)[face_index] != triangle.source_triangle))
                return true;

            const Vec3f& target_normal = target_selector.m_face_normals[face_index];
            const Vec3i32& face = target_mesh.its.indices[face_index];
            const Vec3f& t0 = target_mesh.its.vertices[face(0)];
            const Vec3f& t1 = target_mesh.its.vertices[face(1)];
            const Vec3f&   t2            = target_mesh.its.vertices[face(2)];

            // Cut caps can have almost the same normal and projected footprint
            // as an original surface. Only transfer paint to the original plane.
            if (std::abs((t0 - p0).dot(source_normal)) > TriangleCursor::tolerance ||
                std::abs((t1 - p0).dot(source_normal)) > TriangleCursor::tolerance ||
                std::abs((t2 - p0).dot(source_normal)) > TriangleCursor::tolerance)
                return true;

            const bool source_face_match = target_face_source_faces && face_index < target_face_source_faces->size() &&
                                           (*target_face_source_faces)[face_index] == triangle.source_triangle;
            if (source_face_match || TriangleCursor::normals_match(target_normal, -source_normal)) {
                // Planar cutting commonly produces faces that are exact subsets of
                // a source face. Preserve those directly and avoid needlessly
                // subdividing a large target triangle along coincident edges.
                if (source_coordinates.is_point_inside_triangle(t0, TriangleCursor::tolerance) &&
                    source_coordinates.is_point_inside_triangle(t1, TriangleCursor::tolerance) &&
                    source_coordinates.is_point_inside_triangle(t2, TriangleCursor::tolerance)) {
                    target_selector.set_facet(static_cast<int>(face_index), triangle.get_state());
                } else if (triangles_overlap(p0, p1, p2, t0, t1, t2)) {
                    target_selector.select_patch(static_cast<int>(face_index),
                                                 TriangleCursor::build_cursor(source_selector, triangle, source_normal),
                                                 triangle.get_state(), Transform3d::Identity(), true);
                }
            }
            return true;
        });
    }

    return target_selector.serialize();
}

} // namespace Slic3r
