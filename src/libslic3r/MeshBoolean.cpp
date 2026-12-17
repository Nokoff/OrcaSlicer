#include "Exception.hpp"
#include "MeshBoolean.hpp"
#include "MeshSplitImpl.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TryCatchSignal.hpp"
#include "libslic3r/format.hpp"
#undef PI

#include <boost/next_prior.hpp>
#include "boost/log/trivial.hpp"
#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <optional>
#include <unordered_map>
#include <numeric>
#include <tuple>
#include <utility>
// Include igl first. It defines "L" macro which then clashes with our localization
#include <igl/copyleft/cgal/mesh_boolean.h>
#undef L

// CGAL headers
#include <CGAL/Polygon_mesh_processing/corefinement.h>
#include <CGAL/Exact_integer.h>
#include <CGAL/Surface_mesh.h>
#include <CGAL/Cartesian_converter.h>
#include <CGAL/Polygon_mesh_processing/orient_polygon_soup.h>
#include <CGAL/Polygon_mesh_processing/repair.h>
#include <CGAL/Polygon_mesh_processing/remesh.h>
#include <CGAL/Polygon_mesh_processing/polygon_soup_to_polygon_mesh.h>
#include <CGAL/Polygon_mesh_processing/orientation.h>
#include <CGAL/Polygon_mesh_processing/intersection.h>
#include <CGAL/Side_of_triangle_mesh.h>
// BBS: for segment
#include <CGAL/mesh_segmentation.h>
#include <CGAL/property_map.h>
#include <CGAL/boost/graph/copy_face_graph.h>
#include <CGAL/boost/graph/Face_filtered_graph.h>
#include <CGAL/AABB_face_graph_triangle_primitive.h>
#include <CGAL/AABB_traits.h>
#include <CGAL/AABB_tree.h>
// BBS: for boolean using mcut
#include "mcut/include/mcut/mcut.h"

namespace Slic3r {
namespace MeshBoolean {

using MapMatrixXfUnaligned = Eigen::Map<const Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor | Eigen::DontAlign>>;
using MapMatrixXiUnaligned = Eigen::Map<const Eigen::Matrix<int,   Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor | Eigen::DontAlign>>;

TriangleMesh eigen_to_triangle_mesh(const EigenMesh &emesh)
{
    auto &VC = emesh.first; auto &FC = emesh.second;

    indexed_triangle_set its;
    its.vertices.reserve(size_t(VC.rows()));
    its.indices.reserve(size_t(FC.rows()));

    for (Eigen::Index i = 0; i < VC.rows(); ++i)
        its.vertices.emplace_back(VC.row(i).cast<float>());

    for (Eigen::Index i = 0; i < FC.rows(); ++i)
        its.indices.emplace_back(FC.row(i));

    return TriangleMesh { std::move(its) };
}

EigenMesh triangle_mesh_to_eigen(const TriangleMesh &mesh)
{
    EigenMesh emesh;
    emesh.first = MapMatrixXfUnaligned(mesh.its.vertices.front().data(),
                                       Eigen::Index(mesh.its.vertices.size()),
                                       3).cast<double>();

    emesh.second = MapMatrixXiUnaligned(mesh.its.indices.front().data(),
                                        Eigen::Index(mesh.its.indices.size()),
                                        3);
    return emesh;
}

void minus(EigenMesh &A, const EigenMesh &B)
{
    auto &[VA, FA] = A;
    auto &[VB, FB] = B;

    Eigen::MatrixXd VC;
    Eigen::MatrixXi FC;
    igl::MeshBooleanType boolean_type(igl::MESH_BOOLEAN_TYPE_MINUS);
    igl::copyleft::cgal::mesh_boolean(VA, FA, VB, FB, boolean_type, VC, FC);

    VA = std::move(VC); FA = std::move(FC);
}

void minus(TriangleMesh& A, const TriangleMesh& B)
{
    EigenMesh eA = triangle_mesh_to_eigen(A);
    minus(eA, triangle_mesh_to_eigen(B));
    A = eigen_to_triangle_mesh(eA);
}

void self_union(EigenMesh &A)
{
    EigenMesh result;
    auto &[V, F] = A;
    auto &[VC, FC] = result;

    igl::MeshBooleanType boolean_type(igl::MESH_BOOLEAN_TYPE_UNION);
    igl::copyleft::cgal::mesh_boolean(V, F, Eigen::MatrixXd(), Eigen::MatrixXi(), boolean_type, VC, FC);

    A = std::move(result);
}

void self_union(TriangleMesh& mesh)
{
    auto eM = triangle_mesh_to_eigen(mesh);
    self_union(eM);
    mesh = eigen_to_triangle_mesh(eM);
}

namespace cgal {

namespace CGALProc    = CGAL::Polygon_mesh_processing;
namespace CGALParams  = CGAL::Polygon_mesh_processing::parameters;

using EpecKernel = CGAL::Exact_predicates_exact_constructions_kernel;
using EpicKernel = CGAL::Exact_predicates_inexact_constructions_kernel;
using _EpicMesh = CGAL::Surface_mesh<EpicKernel::Point_3>;
using _EpecMesh = CGAL::Surface_mesh<EpecKernel::Point_3>;

struct CGALMesh {
    _EpicMesh m;
    CGALMesh() = default;
    CGALMesh(const _EpicMesh& _m) :m(_m) {}
};

void save_CGALMesh(const std::string& fname, const CGALMesh& cgal_mesh) {
    std::ofstream os(fname);
    os << cgal_mesh.m;
    os.close();
}
// /////////////////////////////////////////////////////////////////////////////
// Converions from and to CGAL mesh
// /////////////////////////////////////////////////////////////////////////////

template<class _Mesh> void triangle_mesh_to_cgal(const TriangleMesh& M, _Mesh& out)
{
    using Index3 = std::array<size_t, 3>;

    if (M.empty()) return;

    std::vector<typename _Mesh::Point> points;
    std::vector<Index3> indices;
    points.reserve(M.its.vertices.size());
    indices.reserve(M.its.indices.size());
    for (auto& v : M.its.vertices) points.emplace_back(v.x(), v.y(), v.z());
    for (auto& _f : M.its.indices) {
        auto f = _f.cast<size_t>();
        indices.emplace_back(Index3{ f(0), f(1), f(2) });
    }

    CGALProc::orient_polygon_soup(points, indices);
    CGALProc::polygon_soup_to_polygon_mesh(points, indices, out);

    // Number the faces because 'orient_to_bound_a_volume' needs a face <--> index map
    unsigned index = 0;
    for (auto face : out.faces()) face = CGAL::SM_Face_index(index++);

    if (CGAL::is_closed(out))
        CGALProc::orient_to_bound_a_volume(out);
    else
        throw Slic3r::RuntimeError("Mesh not watertight");
}

template<class _Mesh>
void triangle_mesh_to_cgal(const std::vector<stl_vertex> &                 V,
                           const std::vector<stl_triangle_vertex_indices> &F,
                           _Mesh &out)
{
    if (F.empty()) return;

    size_t vertices_count = V.size();
    size_t edges_count    = (F.size()* 3) / 2;
    size_t faces_count    = F.size();
    out.reserve(vertices_count, edges_count, faces_count);

    for (auto &v : V)
        out.add_vertex(typename _Mesh::Point{v.x(), v.y(), v.z()});

    using VI = typename _Mesh::Vertex_index;
    for (auto &f : F)
        out.add_face(VI(f(0)), VI(f(1)), VI(f(2)));
}

inline Vec3f to_vec3f(const _EpicMesh::Point& v)
{
    return { float(v.x()), float(v.y()), float(v.z()) };
}

inline Vec3f to_vec3f(const _EpecMesh::Point& v)
{
    CGAL::Cartesian_converter<EpecKernel, EpicKernel> cvt;
    auto iv = cvt(v);
    return { float(iv.x()), float(iv.y()), float(iv.z()) };
}

template<class _Mesh>
indexed_triangle_set cgal_to_indexed_triangle_set(const _Mesh &cgalmesh)
{
    indexed_triangle_set its;
    its.vertices.reserve(cgalmesh.num_vertices());
    its.indices.reserve(cgalmesh.num_faces());

    const auto &faces = cgalmesh.faces();
    const auto &vertices = cgalmesh.vertices();
    int vsize = int(vertices.size());

    for (const auto &vi : vertices) {
        auto &v = cgalmesh.point(vi); // Don't ask...
        its.vertices.emplace_back(to_vec3f(v));
    }

    for (const auto &face : faces) {
        auto vtc = cgalmesh.vertices_around_face(cgalmesh.halfedge(face));

        int i = 0;
        Vec3i32 facet;
        for (auto v : vtc) {
            int iv = v;
            if (i > 2 || iv < 0 || iv >= vsize) { i = 0; break; }
            facet(i++) = iv;
        }

        if (i == 3)
            its.indices.emplace_back(facet);
    }

    return its;
}

template<class _Mesh> TriangleMesh cgal_to_triangle_mesh(const _Mesh &cgalmesh)
{
    indexed_triangle_set its = cgal_to_indexed_triangle_set(cgalmesh);
    return TriangleMesh(std::move(its));
}

std::unique_ptr<CGALMesh, CGALMeshDeleter>
triangle_mesh_to_cgal(const std::vector<stl_vertex> &V,
                      const std::vector<stl_triangle_vertex_indices> &F)
{
    std::unique_ptr<CGALMesh, CGALMeshDeleter> out(new CGALMesh{});
    triangle_mesh_to_cgal(V, F, out->m);
    return out;
}

TriangleMesh cgal_to_triangle_mesh(const CGALMesh &cgalmesh)
{
    return TriangleMesh{cgal_to_indexed_triangle_set(cgalmesh.m)};
}

indexed_triangle_set cgal_to_indexed_triangle_set(const CGALMesh &cgalmesh)
{
    return cgal_to_indexed_triangle_set(cgalmesh.m);
}

// /////////////////////////////////////////////////////////////////////////////
// Boolean operations for CGAL meshes
// /////////////////////////////////////////////////////////////////////////////

static bool _cgal_diff(CGALMesh &A, CGALMesh &B, CGALMesh &R)
{
    const auto &p = CGALParams::throw_on_self_intersection(true);
    return CGALProc::corefine_and_compute_difference(A.m, B.m, R.m, p, p);
}

static bool _cgal_union(CGALMesh &A, CGALMesh &B, CGALMesh &R)
{
    const auto &p = CGALParams::throw_on_self_intersection(true);
    return CGALProc::corefine_and_compute_union(A.m, B.m, R.m, p, p);
}

static bool _cgal_intersection(CGALMesh &A, CGALMesh &B, CGALMesh &R)
{
    const auto &p = CGALParams::throw_on_self_intersection(true);
    return CGALProc::corefine_and_compute_intersection(A.m, B.m, R.m, p, p);
}

template<class Op> void _cgal_do(Op &&op, CGALMesh &A, CGALMesh &B)
{
    bool success = false;
    bool hw_fail = false;
    try {
        CGALMesh result;
        try_catch_signal({SIGSEGV, SIGFPE}, [&success, &A, &B, &result, &op] {
            success = op(A, B, result);
        }, [&] { hw_fail = true; });
        A = std::move(result);      // In-place operation does not work
    } catch (...) {
        success = false;
    }

    if (hw_fail)
        throw Slic3r::HardCrash("CGAL mesh boolean operation crashed.");

    if (! success)
        throw Slic3r::RuntimeError("CGAL mesh boolean operation failed.");
}

void minus(CGALMesh &A, CGALMesh &B) { _cgal_do(_cgal_diff, A, B); }
void plus(CGALMesh &A, CGALMesh &B) { _cgal_do(_cgal_union, A, B); }
void intersect(CGALMesh &A, CGALMesh &B) { _cgal_do(_cgal_intersection, A, B); }
bool does_self_intersect(const CGALMesh &mesh) { return CGALProc::does_self_intersect(mesh.m); }
// BBS
void segment(CGALMesh& src, std::vector<CGALMesh>& dst, double smoothing_alpha = 0.5, int segment_number=5)
{
    typedef boost::graph_traits<_EpicMesh>::face_descriptor face_descriptor;
    typedef _EpicMesh::Property_map<face_descriptor, double> Facet_double_map;
    typedef CGAL::Face_filtered_graph<_EpicMesh> Filtered_graph;

    _EpicMesh mesh = src.m;
    Facet_double_map sdf_property_map;

    sdf_property_map = mesh.add_property_map<face_descriptor, double>("f:sdf").first;

    CGAL::sdf_values(mesh, sdf_property_map);

    // create a property-map for segment-ids
    typedef _EpicMesh::Property_map<face_descriptor, std::size_t> Facet_int_map;
    Facet_int_map segment_property_map = mesh.add_property_map<face_descriptor, std::size_t>("f:sid").first;;
    // segment the mesh using default parameters for number of levels, and smoothing lambda
    // Any other scalar values can be used instead of using SDF values computed using the CGAL function
    std::size_t number_of_segments = CGAL::segmentation_from_sdf_values(mesh, sdf_property_map, segment_property_map, segment_number, smoothing_alpha);
    //print area of each segment and then put it in a Mesh and print it in an OFF file
    Filtered_graph segment_mesh(mesh);
    _EpicMesh mesh_merged;
    for (std::size_t id = 0; id < number_of_segments; ++id)
    {
        segment_mesh.set_selected_faces(id, segment_property_map);
        //std::cout << "Segment " << id << "'s area is : " << CGAL::Polygon_mesh_processing::area(segment_mesh) << std::endl;
        _EpicMesh out;
        CGAL::copy_face_graph(segment_mesh, out);

        // save_CGALMesh("out.off", out);

        // fill holes
        typedef boost::graph_traits<_EpicMesh>::halfedge_descriptor      halfedge_descriptor;
        typedef boost::graph_traits<_EpicMesh>::vertex_descriptor        vertex_descriptor;
        std::vector<halfedge_descriptor> border_cycles;
        CGAL::Polygon_mesh_processing::extract_boundary_cycles(out, std::back_inserter(border_cycles));
        for (halfedge_descriptor h : border_cycles)
        {
            std::vector<face_descriptor>  patch_facets;
#if 0
            std::vector<vertex_descriptor> patch_vertices;
            CGAL::Polygon_mesh_processing::triangulate_and_refine_hole(out, h, std::back_inserter(patch_facets),
                std::back_inserter(patch_vertices));
            std::cout << "* Number of facets in constructed patch: " << patch_facets.size() << std::endl;
            std::cout << "  Number of vertices in constructed patch: " << patch_vertices.size() << std::endl;
#else
            CGAL::Polygon_mesh_processing::triangulate_hole(out, h, std::back_inserter(patch_facets));
#endif
        }

        //if (id > 2) {
        //    mesh_merged.join(out);
        //}
        //else
        {
            dst.emplace_back(std::move(CGALMesh(out)));
        }
    }
    //if (mesh_merged.is_empty() == false) {
    //    CGAL::Polygon_mesh_processing::stitch_borders(mesh_merged);
    //    dst.emplace_back(std::move(CGALMesh(mesh_merged)));
    //}
}

std::vector<TriangleMesh> segment(const TriangleMesh& src, double smoothing_alpha, int segment_number)
{
    CGALMesh in_cgal_mesh;
    MeshBoolean::cgal::triangle_mesh_to_cgal(src, in_cgal_mesh.m);
    std::vector<CGALMesh> out_cgal_meshes;
    segment(in_cgal_mesh, out_cgal_meshes, smoothing_alpha, segment_number);

    std::vector<TriangleMesh> out_meshes;
    for (auto& outf_cgal_mesh: out_cgal_meshes)
    {
        out_meshes.emplace_back(std::move(cgal_to_triangle_mesh(outf_cgal_mesh.m)));
    }

    return out_meshes;
}

std::vector<size_t> segment_face_ids(const indexed_triangle_set& proxy_mesh,
                                     const indexed_triangle_set& target_mesh,
                                     double                      smoothing_alpha,
                                     size_t                      segment_number,
                                     size_t                      number_of_rays)
{
    std::vector<std::vector<size_t>> results =
        segment_face_ids_multi(proxy_mesh, target_mesh, {{smoothing_alpha, segment_number}}, number_of_rays);
    return results.empty() ? std::vector<size_t>() : std::move(results.front());
}

std::vector<std::vector<size_t>> segment_face_ids_multi(
    const indexed_triangle_set&                   proxy_mesh,
    const indexed_triangle_set&                   target_mesh,
    const std::vector<std::pair<double, size_t>>& configurations,
    size_t                                        number_of_rays)
{
    std::vector<std::vector<size_t>> results(configurations.size());
    if (proxy_mesh.indices.empty() || target_mesh.indices.empty() || configurations.empty())
        return results;

    _EpicMesh mesh;
    triangle_mesh_to_cgal(TriangleMesh(proxy_mesh), mesh);
    if (mesh.num_faces() != proxy_mesh.indices.size() || !CGAL::is_closed(mesh))
        throw Slic3r::RuntimeError("Shape-diameter segmentation requires a closed manifold mesh.");

    using face_descriptor = boost::graph_traits<_EpicMesh>::face_descriptor;
    using Facet_double_map = _EpicMesh::Property_map<face_descriptor, double>;
    using Facet_int_map = _EpicMesh::Property_map<face_descriptor, std::size_t>;

    Facet_double_map sdf_property_map = mesh.add_property_map<face_descriptor, double>("f:sdf").first;
    CGAL::sdf_values(mesh, sdf_property_map, 2.0 / 3.0 * CGAL_PI, std::max(number_of_rays, size_t(1)), true);
    std::vector<Facet_int_map> segment_property_maps;
    segment_property_maps.reserve(configurations.size());
    for (size_t config_idx = 0; config_idx < configurations.size(); ++config_idx) {
        const auto [smoothing_alpha, segment_number] = configurations[config_idx];
        Facet_int_map segment_property_map =
            mesh.add_property_map<face_descriptor, std::size_t>("f:sid_" + std::to_string(config_idx)).first;
        CGAL::segmentation_from_sdf_values(mesh,
                                           sdf_property_map,
                                           segment_property_map,
                                           std::max(segment_number, size_t(1)),
                                           std::clamp(smoothing_alpha, 0., 1.));
        segment_property_maps.push_back(segment_property_map);
        results[config_idx].reserve(target_mesh.indices.size());
    }

    using Primitive = CGAL::AABB_face_graph_triangle_primitive<_EpicMesh>;
    using Aabb_traits = CGAL::AABB_traits<EpicKernel, Primitive>;
    using Aabb_tree = CGAL::AABB_tree<Aabb_traits>;
    Aabb_tree tree(mesh.faces().begin(), mesh.faces().end(), mesh);
    tree.accelerate_distance_queries();

    for (const Vec3i32& face : target_mesh.indices) {
        const Vec3f center =
            (target_mesh.vertices[face[0]] + target_mesh.vertices[face[1]] + target_mesh.vertices[face[2]]) / 3.f;
        const EpicKernel::Point_3 query(center.x(), center.y(), center.z());
        const face_descriptor closest_face = tree.closest_point_and_primitive(query).second;
        for (size_t config_idx = 0; config_idx < segment_property_maps.size(); ++config_idx)
            results[config_idx].push_back(segment_property_maps[config_idx][closest_face]);
    }
    return results;
}

void merge(std::vector<_EpicMesh>& srcs, _EpicMesh& dst)
{
    _EpicMesh mesh_merged;
    for (size_t i = 0; i < srcs.size(); i++)
    {
        mesh_merged.join(srcs[i]);
    }
    if (mesh_merged.is_empty() == false) {
        CGAL::Polygon_mesh_processing::stitch_borders(mesh_merged);
        dst = std::move(mesh_merged);
    }
}

TriangleMesh merge(std::vector<TriangleMesh> meshes)
{
    std::vector<_EpicMesh> srcs(meshes.size());
    for (size_t i = 0; i < meshes.size(); i++)
    {
        MeshBoolean::cgal::triangle_mesh_to_cgal(meshes[i], srcs[i]);
    }
    _EpicMesh dst;
    merge(srcs, dst);
    return cgal_to_triangle_mesh(dst);
}

template<class Op> void _mesh_boolean_do(Op &&op, indexed_triangle_set &A, const indexed_triangle_set &B)
{
    CGALMesh meshA;
    CGALMesh meshB;
    triangle_mesh_to_cgal(A.vertices, A.indices, meshA.m);
    triangle_mesh_to_cgal(B.vertices, B.indices, meshB.m);

    _cgal_do(op, meshA, meshB);

    A = cgal_to_indexed_triangle_set(meshA.m);
}

template<class Op> void _mesh_boolean_do(Op &&op, TriangleMesh &A, const TriangleMesh &B)
{
    CGALMesh meshA;
    CGALMesh meshB;
    triangle_mesh_to_cgal(A.its.vertices, A.its.indices, meshA.m);
    triangle_mesh_to_cgal(B.its.vertices, B.its.indices, meshB.m);

    _cgal_do(op, meshA, meshB);

    A = cgal_to_triangle_mesh(meshA);
}

void minus(TriangleMesh &A, const TriangleMesh &B)
{
    _mesh_boolean_do(_cgal_diff, A, B);
}

void plus(TriangleMesh &A, const TriangleMesh &B)
{
    _mesh_boolean_do(_cgal_union, A, B);
}

void intersect(TriangleMesh &A, const TriangleMesh &B)
{
    _mesh_boolean_do(_cgal_intersection, A, B);
}

void minus(indexed_triangle_set &A, const indexed_triangle_set &B)
{
    _mesh_boolean_do(_cgal_diff, A, B);
}

void plus(indexed_triangle_set &A, const indexed_triangle_set &B)
{
    _mesh_boolean_do(_cgal_union, A, B);
}

void intersect(indexed_triangle_set &A, const indexed_triangle_set &B)
{
    _mesh_boolean_do(_cgal_intersection, A, B);
}

bool does_self_intersect(const TriangleMesh &mesh)
{
    CGALMesh cgalm;
    triangle_mesh_to_cgal(mesh.its.vertices, mesh.its.indices, cgalm.m);
    return CGALProc::does_self_intersect(cgalm.m);
}

void CGALMeshDeleter::operator()(CGALMesh *ptr) { delete ptr; }

bool does_bound_a_volume(const CGALMesh &mesh)
{
    return CGAL::is_closed(mesh.m) && CGALProc::does_bound_a_volume(mesh.m);
}

bool empty(const CGALMesh &mesh)
{
    return mesh.m.is_empty();
}

CGALMeshPtr clone(const CGALMesh &m)
{
    return CGALMeshPtr{new CGALMesh{m}};
}

} // namespace cgal


namespace mcut {
/* BBS: MusangKing
 * mcut mesh array format for Boolean Opts calculation
 */
struct McutMesh
{
    // variables for mesh data in a format suited for mcut
    std::vector<uint32_t> faceSizesArray;
    std::vector<uint32_t> faceIndicesArray;
    std::vector<double>   vertexCoordsArray;
    std::vector<uint8_t>  source_faces;
    std::vector<size_t>   source_face_ids;
};
void McutMeshDeleter::operator()(McutMesh *ptr) { delete ptr; }

bool empty(const McutMesh &mesh) { return mesh.vertexCoordsArray.empty() || mesh.faceIndicesArray.empty(); }
void triangle_mesh_to_mcut(const TriangleMesh &src_mesh, McutMesh &srcMesh, const Transform3d &src_nm = Transform3d::Identity())
{
    // vertices precision convention and copy
    srcMesh.vertexCoordsArray.reserve(src_mesh.its.vertices.size() * 3);
    for (int i = 0; i < src_mesh.its.vertices.size(); ++i) {
        const Vec3d v = src_nm * src_mesh.its.vertices[i].cast<double>();
        srcMesh.vertexCoordsArray.push_back(v[0]);
        srcMesh.vertexCoordsArray.push_back(v[1]);
        srcMesh.vertexCoordsArray.push_back(v[2]);
    }

    // faces copy
    srcMesh.faceIndicesArray.reserve(src_mesh.its.indices.size() * 3);
    srcMesh.faceSizesArray.reserve(src_mesh.its.indices.size());
    for (int i = 0; i < src_mesh.its.indices.size(); ++i) {
        const int &f0 = src_mesh.its.indices[i][0];
        const int &f1 = src_mesh.its.indices[i][1];
        const int &f2 = src_mesh.its.indices[i][2];
        srcMesh.faceIndicesArray.push_back(f0);
        srcMesh.faceIndicesArray.push_back(f1);
        srcMesh.faceIndicesArray.push_back(f2);

        srcMesh.faceSizesArray.push_back((uint32_t) 3);
    }
}

McutMeshPtr triangle_mesh_to_mcut(const indexed_triangle_set &M)
{
    std::unique_ptr<McutMesh, McutMeshDeleter> out(new McutMesh{});
    TriangleMesh                               trimesh(M);
    triangle_mesh_to_mcut(trimesh, *out.get());
    return out;
}

TriangleMesh mcut_to_triangle_mesh(const McutMesh &mcutmesh)
{
    uint32_t ccVertexCount = mcutmesh.vertexCoordsArray.size() / 3;
    auto    &ccVertices    = mcutmesh.vertexCoordsArray;
    auto    &ccFaceIndices = mcutmesh.faceIndicesArray;
    auto    &faceSizes     = mcutmesh.faceSizesArray;
    uint32_t ccFaceCount   = faceSizes.size();
    // rearrange vertices/faces and save into result mesh
    std::vector<Vec3f> vertices(ccVertexCount);
    for (uint32_t i = 0; i < ccVertexCount; i++) {
        vertices[i][0] = (float) ccVertices[(uint64_t) i * 3 + 0];
        vertices[i][1] = (float) ccVertices[(uint64_t) i * 3 + 1];
        vertices[i][2] = (float) ccVertices[(uint64_t) i * 3 + 2];
    }

    // output faces
    int faceVertexOffsetBase = 0;

    // for each face in CC
    std::vector<Vec3i32> faces(ccFaceCount);
    for (uint32_t f = 0; f < ccFaceCount; ++f) {
        int faceSize = faceSizes.at(f);

        // for each vertex in face
        for (int v = 0; v < faceSize; v++) { faces[f][v] = ccFaceIndices[(uint64_t) faceVertexOffsetBase + v]; }
        faceVertexOffsetBase += faceSize;
    }

    TriangleMesh out(vertices, faces);
    return out;
}

void merge_mcut_meshes(McutMesh& src, const McutMesh& cut) {
    const std::vector<uint8_t> src_origins = src.source_faces;
    const std::vector<uint8_t> cut_origins = cut.source_faces;
    const std::vector<size_t> src_face_ids = src.source_face_ids;
    const std::vector<size_t> cut_face_ids = cut.source_face_ids;
    indexed_triangle_set all_its;
    TriangleMesh tri_src = mcut_to_triangle_mesh(src);
    TriangleMesh tri_cut = mcut_to_triangle_mesh(cut);
    its_merge(all_its, tri_src.its);
    its_merge(all_its, tri_cut.its);
    src = *triangle_mesh_to_mcut(all_its);
    src.source_faces = src_origins;
    src.source_faces.insert(src.source_faces.end(), cut_origins.begin(), cut_origins.end());
    src.source_face_ids = src_face_ids;
    src.source_face_ids.insert(src.source_face_ids.end(), cut_face_ids.begin(), cut_face_ids.end());
}

// The splitter preserves each part's face order in part_face_indices.
bool map_boolean_face_provenance(const McutMesh& mesh, const std::vector<size_t>& part_face_indices,
                                 std::vector<uint8_t>& part_classes, std::vector<size_t>& part_face_ids)
{
    if (mesh.source_faces.size() != mesh.faceSizesArray.size() || mesh.source_face_ids.size() != mesh.faceSizesArray.size())
        return false;

    part_classes.reserve(part_face_indices.size());
    part_face_ids.reserve(part_face_indices.size());
    for (size_t face : part_face_indices) {
        part_classes.push_back(mesh.source_faces[face]);
        part_face_ids.push_back(mesh.source_face_ids[face]);
    }
    return true;
}

MCAPI_ATTR void MCAPI_CALL mcDebugOutput(McDebugSource source,
    McDebugType type,
    unsigned int id,
    McDebugSeverity severity,
    size_t length,
    const char* message,
    const void* userParam)
{
    BOOST_LOG_TRIVIAL(debug)<<Slic3r::format("mcut mcDebugOutput message ( %d ): %s ", id, message);

    switch (source) {
        case MC_DEBUG_SOURCE_API:
            BOOST_LOG_TRIVIAL(debug)<<("Source: API");
            break;
        case MC_DEBUG_SOURCE_KERNEL:
            BOOST_LOG_TRIVIAL(debug)<<("Source: Kernel");
            break;
        }

    switch (type) {
        case MC_DEBUG_TYPE_ERROR:
            BOOST_LOG_TRIVIAL(debug)<<("Type: Error");
            break;
        case MC_DEBUG_TYPE_DEPRECATED_BEHAVIOR:
            BOOST_LOG_TRIVIAL(debug)<<("Type: Deprecated Behaviour");
            break;
        case MC_DEBUG_TYPE_OTHER:
            BOOST_LOG_TRIVIAL(debug)<<("Type: Other");
            break;
        }

    switch (severity) {
        case MC_DEBUG_SEVERITY_HIGH:
            BOOST_LOG_TRIVIAL(debug)<<("Severity: high");
            break;
        case MC_DEBUG_SEVERITY_MEDIUM:
            BOOST_LOG_TRIVIAL(debug)<<("Severity: medium");
            break;
        case MC_DEBUG_SEVERITY_LOW:
            BOOST_LOG_TRIVIAL(debug)<<("Severity: low");
            break;
        case MC_DEBUG_SEVERITY_NOTIFICATION:
            BOOST_LOG_TRIVIAL(debug)<<("Severity: notification");
            break;
        }
}


// Ray-parity test for whether `mesh` (closed, triangulated) encloses the
// sample points of `probe`. Several samples and skewed rays vote, so a sample
// lying on a surface or a ray grazing an edge does not decide the answer.
static bool mcut_mesh_inside(const McutMesh& probe, const McutMesh& mesh)
{
    const size_t probe_vertices = probe.vertexCoordsArray.size() / 3;
    const size_t triangles = mesh.faceIndicesArray.size() / 3;
    if (probe_vertices == 0 || triangles == 0 || mesh.faceIndicesArray.size() != 3 * mesh.faceSizesArray.size())
        return false;
    auto vertex = [](const McutMesh& m, size_t i) {
        return Vec3d(m.vertexCoordsArray[3 * i], m.vertexCoordsArray[3 * i + 1], m.vertexCoordsArray[3 * i + 2]);
    };
    const Vec3d directions[] = { Vec3d(0.5772, 0.5774, 0.5776).normalized(), Vec3d(-0.3127, 0.8091, -0.4975).normalized(),
                                 Vec3d(0.7211, -0.2357, -0.6516).normalized() };
    const size_t samples = std::min<size_t>(probe_vertices, 5);
    int inside_votes = 0, votes = 0;
    for (size_t s = 0; s < samples; ++s) {
        const Vec3d origin = vertex(probe, s * probe_vertices / samples);
        for (const Vec3d& dir : directions) {
            size_t hits = 0;
            for (size_t t = 0; t < triangles; ++t) {
                const Vec3d a = vertex(mesh, mesh.faceIndicesArray[3 * t]);
                const Vec3d e1 = vertex(mesh, mesh.faceIndicesArray[3 * t + 1]) - a;
                const Vec3d e2 = vertex(mesh, mesh.faceIndicesArray[3 * t + 2]) - a;
                const Vec3d p = dir.cross(e2);
                const double det = e1.dot(p);
                if (std::abs(det) < 1e-12)
                    continue;
                const Vec3d tv = origin - a;
                const double u = tv.dot(p) / det;
                if (u < 0. || u > 1.)
                    continue;
                const Vec3d q = tv.cross(e1);
                const double v = dir.dot(q) / det;
                if (v < 0. || u + v > 1.)
                    continue;
                if (e2.dot(q) / det > 1e-9)
                    ++hits;
            }
            inside_votes += hits % 2;
            ++votes;
        }
    }
    return 2 * inside_votes > votes;
}

bool do_boolean_single(McutMesh &srcMesh, const McutMesh &cutMesh, const std::string &boolean_opts)
{
    // create context
    McContext context = MC_NULL_HANDLE;
    McResult  err     = mcCreateContext(&context, 0);
    // add debug callback according to https://cutdigital.github.io/mcut.site/tutorials/debugging/
    mcDebugMessageCallback(context, mcDebugOutput, nullptr);
    mcDebugMessageControl(
        context,
        MC_DEBUG_SOURCE_ALL,
        MC_DEBUG_TYPE_ERROR,
        MC_DEBUG_SEVERITY_MEDIUM,
        true);
    // We can either let MCUT compute all possible meshes (including patches etc.), or we can
    // constrain the library to compute exactly the boolean op mesh we want. This 'constrained' case
    // is done with the following flags.
    // NOTE#1: you can extend these flags by bitwise ORing with additional flags (see `McDispatchFlags' in mcut.h)
    // NOTE#2: below order of columns MATTERS
    const std::map<std::string, McFlags> booleanOpts = {
        {"A_NOT_B", MC_DISPATCH_FILTER_FRAGMENT_SEALING_INSIDE | MC_DISPATCH_FILTER_FRAGMENT_LOCATION_ABOVE},
        {"B_NOT_A", MC_DISPATCH_FILTER_FRAGMENT_SEALING_OUTSIDE | MC_DISPATCH_FILTER_FRAGMENT_LOCATION_BELOW},
        {"UNION", MC_DISPATCH_FILTER_FRAGMENT_SEALING_OUTSIDE | MC_DISPATCH_FILTER_FRAGMENT_LOCATION_ABOVE},
        {"INTERSECTION", MC_DISPATCH_FILTER_FRAGMENT_SEALING_INSIDE | MC_DISPATCH_FILTER_FRAGMENT_LOCATION_BELOW},
    };

    std::map<std::string, McFlags>::const_iterator it          = booleanOpts.find(boolean_opts);
    if (it == booleanOpts.end()) {
        mcReleaseContext(context);
        return false;
    }
    McFlags                                        boolOpFlags = it->second | MC_DISPATCH_INCLUDE_FACE_MAP;

    if (srcMesh.vertexCoordsArray.empty() && (boolean_opts == "UNION" || boolean_opts == "B_NOT_A")) {
        srcMesh = cutMesh;
        if (srcMesh.source_faces.empty())
            srcMesh.source_faces.assign(srcMesh.faceSizesArray.size(), 0);
        if (srcMesh.source_face_ids.empty())
            srcMesh.source_face_ids.assign(srcMesh.faceSizesArray.size(), no_source_face);
        mcReleaseContext(context);
        return true;
    }

    err = mcDispatch(context,
                     MC_DISPATCH_VERTEX_ARRAY_DOUBLE |          // vertices are in array of doubles
                         MC_DISPATCH_ENFORCE_GENERAL_POSITION | // perturb if necessary
                         boolOpFlags,                           // filter flags which specify the type of output we want
                     // source mesh
                     reinterpret_cast<const void *>(srcMesh.vertexCoordsArray.data()), reinterpret_cast<const uint32_t *>(srcMesh.faceIndicesArray.data()),
                     srcMesh.faceSizesArray.data(), static_cast<uint32_t>(srcMesh.vertexCoordsArray.size() / 3), static_cast<uint32_t>(srcMesh.faceSizesArray.size()),
                     // cut mesh
                     reinterpret_cast<const void *>(cutMesh.vertexCoordsArray.data()), cutMesh.faceIndicesArray.data(), cutMesh.faceSizesArray.data(),
                     static_cast<uint32_t>(cutMesh.vertexCoordsArray.size() / 3), static_cast<uint32_t>(cutMesh.faceSizesArray.size()));
    if (err != MC_NO_ERROR) {
        BOOST_LOG_TRIVIAL(debug) << "MCUT mcDispatch fails! err=" << err;
        mcReleaseContext(context);
        if (boolean_opts == "UNION") {
            merge_mcut_meshes(srcMesh, cutMesh);
            return true;
        }
        return false;
    }

    // query the number of available connected component
    uint32_t numConnComps = 0;
    err = mcGetConnectedComponents(context, MC_CONNECTED_COMPONENT_TYPE_FRAGMENT, 0, NULL, &numConnComps);
    if (err != MC_NO_ERROR) {
        BOOST_LOG_TRIVIAL(debug) << "MCUT mcGetConnectedComponents fails! err=" << err << ", numConnComps" << numConnComps;
        mcReleaseContext(context);
        return false;
    }
    if (numConnComps == 0) {
        // No fragments. If MCUT found an intersection (seams) it failed to seal
        // the cut, which is an error, not an empty result.
        uint32_t numSeams = 0;
        if (mcGetConnectedComponents(context, MC_CONNECTED_COMPONENT_TYPE_SEAM, 0, NULL, &numSeams) != MC_NO_ERROR || numSeams != 0) {
            BOOST_LOG_TRIVIAL(debug) << "MCUT produced seams but no fragments; the cut could not be sealed";
            mcReleaseContext(context);
            return false;
        }
        mcReleaseContext(context);
        // The surfaces do not meet, so one mesh is inside the other or they are disjoint.
        const bool src_in_cut = mcut_mesh_inside(srcMesh, cutMesh);
        const bool cut_in_src = !src_in_cut && mcut_mesh_inside(cutMesh, srcMesh);
        if (boolean_opts == "A_NOT_B") {
            if (src_in_cut)
                srcMesh = McutMesh{};
            // Otherwise the cutter misses this part (or sits wholly inside it, which
            // would leave a sealed void MCUT cannot produce): keep it unchanged.
        } else if (boolean_opts == "INTERSECTION") {
            if (cut_in_src)
                srcMesh = cutMesh;
            else if (!src_in_cut)
                srcMesh = McutMesh{};
        } else if (boolean_opts == "UNION") {
            if (src_in_cut)
                srcMesh = cutMesh;
            else if (!cut_in_src)
                merge_mcut_meshes(srcMesh, cutMesh);
        } else { // B_NOT_A
            if (cut_in_src)
                srcMesh = McutMesh{};
            else
                srcMesh = cutMesh;
        }
        return true;
    }

    std::vector<McConnectedComponent> connectedComponents(numConnComps, MC_NULL_HANDLE);
    err = mcGetConnectedComponents(context, MC_CONNECTED_COMPONENT_TYPE_FRAGMENT, (uint32_t) connectedComponents.size(), connectedComponents.data(), NULL);

    McutMesh outMesh;
    int N_vertices = 0;
    // traversal of all connected components
    for (int n = 0; n < numConnComps; ++n) {
        // query the data of each connected component from MCUT
        McConnectedComponent connComp = connectedComponents[n];

        // query the vertices
        McSize numBytes                  = 0;
        err                               = mcGetConnectedComponentData(context, connComp, MC_CONNECTED_COMPONENT_DATA_VERTEX_DOUBLE, 0, NULL, &numBytes);
        uint32_t            ccVertexCount = (uint32_t) (numBytes / (sizeof(double) * 3));
        std::vector<double> ccVertices((uint64_t) ccVertexCount * 3u, 0);
        err = mcGetConnectedComponentData(context, connComp, MC_CONNECTED_COMPONENT_DATA_VERTEX_DOUBLE, numBytes, (void *) ccVertices.data(), NULL);

        // Ask for triangles first so MCUT builds its triangulation cache, then
        // query the corresponding source-face map from that cache.
        numBytes = 0;
        err = mcGetConnectedComponentData(context, connComp, MC_CONNECTED_COMPONENT_DATA_FACE_TRIANGULATION, 0, NULL, &numBytes);
        if (err != MC_NO_ERROR || numBytes % (3 * sizeof(uint32_t)) != 0) {
            BOOST_LOG_TRIVIAL(debug) << "MCUT face triangulation query failed! err=" << err;
            mcReleaseConnectedComponents(context, 0, NULL);
            mcReleaseContext(context);
            return false;
        }
        std::vector<uint32_t> ccFaceIndices(numBytes / sizeof(uint32_t), 0);
        if (numBytes != 0) {
            err = mcGetConnectedComponentData(context, connComp, MC_CONNECTED_COMPONENT_DATA_FACE_TRIANGULATION, numBytes,
                                              ccFaceIndices.data(), NULL);
            if (err != MC_NO_ERROR) {
                BOOST_LOG_TRIVIAL(debug) << "MCUT face triangulation read failed! err=" << err;
                mcReleaseConnectedComponents(context, 0, NULL);
                mcReleaseContext(context);
                return false;
            }
        }
        std::vector<uint32_t> faceSizes(ccFaceIndices.size() / 3, 3);
        const uint32_t ccFaceCount = static_cast<uint32_t>(faceSizes.size());

        numBytes = 0;
        err = mcGetConnectedComponentData(context, connComp, MC_CONNECTED_COMPONENT_DATA_FACE_TRIANGULATION_MAP, 0, NULL, &numBytes);
        if (err != MC_NO_ERROR || numBytes % sizeof(uint32_t) != 0) {
            BOOST_LOG_TRIVIAL(debug) << "MCUT face provenance query failed! err=" << err;
            mcReleaseConnectedComponents(context, 0, NULL);
            mcReleaseContext(context);
            return false;
        }
        std::vector<uint32_t> ccFaceSources(numBytes / sizeof(uint32_t));
        if (numBytes != 0) {
            err = mcGetConnectedComponentData(context, connComp, MC_CONNECTED_COMPONENT_DATA_FACE_TRIANGULATION_MAP, numBytes,
                                              ccFaceSources.data(), NULL);
            if (err != MC_NO_ERROR) {
                BOOST_LOG_TRIVIAL(debug) << "MCUT face provenance read failed! err=" << err;
                mcReleaseConnectedComponents(context, 0, NULL);
                mcReleaseContext(context);
                return false;
            }
        }
        if (ccFaceSources.size() != ccFaceCount) {
            BOOST_LOG_TRIVIAL(debug) << "MCUT triangulated face provenance count mismatch: mapped=" << ccFaceSources.size()
                                     << " triangles=" << ccFaceCount;
            mcReleaseConnectedComponents(context, 0, NULL);
            mcReleaseContext(context);
            return false;
        }

        const size_t source_face_count = srcMesh.faceSizesArray.size();
        const size_t cut_face_count = cutMesh.faceSizesArray.size();
        if (srcMesh.source_faces.size() != source_face_count || srcMesh.source_face_ids.size() != source_face_count) {
            BOOST_LOG_TRIVIAL(debug) << "MCUT source provenance does not match source faces";
            mcReleaseConnectedComponents(context, 0, NULL);
            mcReleaseContext(context);
            return false;
        }
        for (uint32_t face_source : ccFaceSources) {
            if (face_source < source_face_count) {
                outMesh.source_faces.push_back(srcMesh.source_faces[face_source]);
                outMesh.source_face_ids.push_back(srcMesh.source_face_ids[face_source]);
            } else if (face_source - source_face_count < cut_face_count) {
                outMesh.source_faces.push_back(0);
                outMesh.source_face_ids.push_back(no_source_face);
            } else {
                BOOST_LOG_TRIVIAL(debug) << "MCUT returned an out-of-range face provenance ID: " << face_source;
                mcReleaseConnectedComponents(context, 0, NULL);
                mcReleaseContext(context);
                return false;
            }
        }

        // Here we show, how to know when connected components, pertain particular boolean operations.
        McPatchLocation patchLocation = (McPatchLocation) 0;
        err                           = mcGetConnectedComponentData(context, connComp, MC_CONNECTED_COMPONENT_DATA_PATCH_LOCATION, sizeof(McPatchLocation), &patchLocation, NULL);

        McFragmentLocation fragmentLocation = (McFragmentLocation) 0;
        err = mcGetConnectedComponentData(context, connComp, MC_CONNECTED_COMPONENT_DATA_FRAGMENT_LOCATION, sizeof(McFragmentLocation), &fragmentLocation, NULL);

        outMesh.vertexCoordsArray.insert(outMesh.vertexCoordsArray.end(), ccVertices.begin(), ccVertices.end());

        // add offset to face index
        for (size_t i = 0; i < ccFaceIndices.size(); i++) {
            ccFaceIndices[i] += N_vertices;
        }

        int faceVertexOffsetBase = 0;

        // for each face in CC
        std::vector<Vec3i32> faces(ccFaceCount);
        for (uint32_t f = 0; f < ccFaceCount; ++f) {
            bool reverseWindingOrder = (fragmentLocation == MC_FRAGMENT_LOCATION_BELOW) && (patchLocation == MC_PATCH_LOCATION_OUTSIDE);
            int  faceSize            = faceSizes.at(f);
            if (reverseWindingOrder) {
                std::vector<uint32_t> faceIndex(faceSize);
                // for each vertex in face
                for (int v = faceSize - 1; v >= 0; v--) { faceIndex[v] = ccFaceIndices[(uint64_t) faceVertexOffsetBase + v]; }
                std::copy(faceIndex.begin(), faceIndex.end(), ccFaceIndices.begin() + faceVertexOffsetBase);
            }
            faceVertexOffsetBase += faceSize;
        }

        outMesh.faceIndicesArray.insert(outMesh.faceIndicesArray.end(), ccFaceIndices.begin(), ccFaceIndices.end());
        outMesh.faceSizesArray.insert(outMesh.faceSizesArray.end(), faceSizes.begin(), faceSizes.end());

        N_vertices += ccVertexCount;
    }

    // free connected component data
    err = mcReleaseConnectedComponents(context, 0, NULL);
    // destroy context
    err = mcReleaseContext(context);

    srcMesh = outMesh;

    return true;
}

bool do_boolean(McutMesh& srcMesh, const McutMesh& cutMesh, const std::string& boolean_opts)
{
    if (boolean_opts != "A_NOT_B" && boolean_opts != "B_NOT_A" && boolean_opts != "UNION" &&
        boolean_opts != "INTERSECTION")
        return false;

    TriangleMesh tri_src = mcut_to_triangle_mesh(srcMesh);
    std::vector<indexed_triangle_set> src_parts;
    std::vector<std::vector<size_t>> src_face_indices;
    its_split(tri_src.its, std::back_inserter(src_parts), &src_face_indices);

    TriangleMesh tri_cut = mcut_to_triangle_mesh(cutMesh);
    std::vector<indexed_triangle_set> cut_parts;
    std::vector<std::vector<size_t>> cut_face_indices;
    its_split(tri_cut.its, std::back_inserter(cut_parts), &cut_face_indices);

    if (src_parts.empty() && boolean_opts == "UNION") {
        srcMesh = cutMesh;
        if (srcMesh.source_faces.empty())
            srcMesh.source_faces.assign(srcMesh.faceSizesArray.size(), 0);
        if (srcMesh.source_face_ids.empty())
            srcMesh.source_face_ids.assign(srcMesh.faceSizesArray.size(), no_source_face);
        return true;
    }
    if (cut_parts.empty()) {
        if (boolean_opts == "INTERSECTION")
            srcMesh = McutMesh{};
        return true;
    }

    // when src mesh has multiple connected components, mcut refuses to work.
    // But we can force it to work by spliting the src mesh into disconnected components,
    // and do booleans seperately, then merge all the results.
    indexed_triangle_set all_its;
    std::vector<uint8_t> all_source_faces;
    std::vector<size_t> all_source_face_ids;
    std::vector<std::vector<uint8_t>> src_part_classes(src_parts.size()), cut_part_classes(cut_parts.size());
    std::vector<std::vector<size_t>> src_part_face_ids(src_parts.size()), cut_part_face_ids(cut_parts.size());
    for (size_t i = 0; i < src_parts.size(); ++i)
        if (!map_boolean_face_provenance(srcMesh, src_face_indices[i], src_part_classes[i], src_part_face_ids[i]))
            return false;
    for (size_t i = 0; i < cut_parts.size(); ++i)
        if (!map_boolean_face_provenance(cutMesh, cut_face_indices[i], cut_part_classes[i], cut_part_face_ids[i]))
            return false;

    if (boolean_opts == "UNION" || boolean_opts == "A_NOT_B") {
        for (size_t i = 0; i < src_parts.size(); i++) {
            auto src_part = triangle_mesh_to_mcut(src_parts[i]);
            src_part->source_faces = src_part_classes[i];
            src_part->source_face_ids = src_part_face_ids[i];
            for (size_t j = 0; j < cut_parts.size(); j++) {
                if (boolean_opts == "A_NOT_B" &&
                    !TriangleMesh(src_parts[i]).bounding_box().intersects(TriangleMesh(cut_parts[j]).bounding_box()))
                    continue;
                auto cut_part = triangle_mesh_to_mcut(cut_parts[j]);
                cut_part->source_faces = cut_part_classes[j];
                cut_part->source_face_ids = cut_part_face_ids[j];
                if (!do_boolean_single(*src_part, *cut_part, boolean_opts))
                    return false;
                if (boolean_opts == "A_NOT_B" && empty(*src_part))
                    break;
            }
            TriangleMesh tri_part = mcut_to_triangle_mesh(*src_part);
            its_merge(all_its, tri_part.its);
            all_source_faces.insert(all_source_faces.end(), src_part->source_faces.begin(), src_part->source_faces.end());
            all_source_face_ids.insert(all_source_face_ids.end(), src_part->source_face_ids.begin(), src_part->source_face_ids.end());
        }
    }
    else if (boolean_opts == "INTERSECTION") {
        for (size_t i = 0; i < src_parts.size(); i++) {
            for (size_t j = 0; j < cut_parts.size(); j++) {
                if (!TriangleMesh(src_parts[i]).bounding_box().intersects(TriangleMesh(cut_parts[j]).bounding_box()))
                    continue;
                auto src_part = triangle_mesh_to_mcut(src_parts[i]);
                src_part->source_faces = src_part_classes[i];
                src_part->source_face_ids = src_part_face_ids[i];
                auto cut_part = triangle_mesh_to_mcut(cut_parts[j]);
                cut_part->source_faces = cut_part_classes[j];
                cut_part->source_face_ids = cut_part_face_ids[j];
                bool success = do_boolean_single(*src_part, *cut_part, boolean_opts);
                if (!success)
                    return false;
                TriangleMesh tri_part = mcut_to_triangle_mesh(*src_part);
                its_merge(all_its, tri_part.its);
                all_source_faces.insert(all_source_faces.end(), src_part->source_faces.begin(), src_part->source_faces.end());
                all_source_face_ids.insert(all_source_face_ids.end(), src_part->source_face_ids.begin(), src_part->source_face_ids.end());
            }
        }
    }
    if (all_its.indices.size() != all_source_faces.size() || all_its.indices.size() != all_source_face_ids.size())
        return false;
    srcMesh = *triangle_mesh_to_mcut(all_its);
    srcMesh.source_faces = std::move(all_source_faces);
    srcMesh.source_face_ids = std::move(all_source_face_ids);
    return true;
}

static bool subtracts_entire_source(const TriangleMesh& source, const TriangleMesh& cutter)
{
    if (source.empty() || cutter.empty())
        return false;
    const BoundingBoxf3 source_bounds = source.bounding_box();
    const BoundingBoxf3 cutter_bounds = cutter.bounding_box();
    if (!source_bounds.defined || !cutter_bounds.defined ||
        (cutter_bounds.min.array() > source_bounds.min.array()).any() ||
        (cutter_bounds.max.array() < source_bounds.max.array()).any())
        return false;

    try {
        auto source_cgal = cgal::triangle_mesh_to_cgal(source);
        auto cutter_cgal = cgal::triangle_mesh_to_cgal(cutter);
        const bool source_self_intersects = cgal::does_self_intersect(*source_cgal);
        const bool cutter_self_intersects = cgal::does_self_intersect(*cutter_cgal);
        if (source_self_intersects || cutter_self_intersects)
            return false;
        const bool surfaces_intersect = cgal::CGALProc::do_intersect(
            source_cgal->m, cutter_cgal->m,
            CGAL::parameters::do_overlap_test_of_bounded_sides(false), CGAL::parameters::all_default());

        CGAL::Side_of_triangle_mesh<cgal::_EpicMesh, cgal::EpicKernel> point_inside_cutter(cutter_cgal->m);
        for (const indexed_triangle_set& part : its_split(source.its)) {
            if (part.vertices.empty())
                continue;
            auto is_inside_or_on_boundary = [&point_inside_cutter](const Vec3f& sample) {
                const cgal::_EpicMesh::Point point(sample.x(), sample.y(), sample.z());
                return point_inside_cutter(point) != CGAL::ON_UNBOUNDED_SIDE;
            };
            if (!surfaces_intersect) {
                if (!is_inside_or_on_boundary(part.vertices.front()))
                    return false;
                continue;
            }
            for (const Vec3f& vertex : part.vertices)
                if (!is_inside_or_on_boundary(vertex))
                    return false;
            for (const auto& face : part.indices) {
                const Vec3f sample = (part.vertices[face(0)] + part.vertices[face(1)] + part.vertices[face(2)]) / 3.f;
                if (!is_inside_or_on_boundary(sample))
                    return false;
            }
        }
        return true;
    } catch (...) {
        // Leave malformed or unsupported input to the primary backend, which
        // reports an operation failure without mutating the caller's meshes.
        return false;
    }
}

// Recover closed shells from zero-thickness sheets and edge contacts. Keep the
// original face IDs so Difference can transfer paint to the surviving surfaces.
static bool prepare_difference_source(const indexed_triangle_set& source, McutMesh& repaired)
{
    using FaceKey = std::array<int, 3>;
    std::vector<std::pair<FaceKey, size_t>> sorted_faces;
    sorted_faces.reserve(source.indices.size());
    for (size_t i = 0; i < source.indices.size(); ++i) {
        const auto& face = source.indices[i];
        FaceKey key{face[0], face[1], face[2]};
        std::sort(key.begin(), key.end());
        sorted_faces.emplace_back(key, i);
    }
    std::sort(sorted_faces.begin(), sorted_faces.end());
    auto direction = [&](size_t id) {
        const auto& f = source.indices[id];
        return (f[0] < f[1]) ^ (f[1] < f[2]) ^ (f[2] < f[0]);
    };
    std::vector<bool> discarded(source.indices.size(), false);
    bool changed = false;
    for (size_t i = 0; i < sorted_faces.size();) {
        size_t end = i + 1;
        while (end < sorted_faces.size() && sorted_faces[end].first == sorted_faces[i].first)
            ++end;
        const auto& key = sorted_faces[i].first;
        if (end - i == 2 && key[0] != key[1] && key[1] != key[2] &&
            direction(sorted_faces[i].second) != direction(sorted_faces[i + 1].second)) {
            discarded[sorted_faces[i].second] = discarded[sorted_faces[i + 1].second] = true;
            changed = true;
        }
        i = end;
    }

    indexed_triangle_set mesh;
    mesh.vertices = source.vertices;
    mesh.indices.reserve(source.indices.size());
    std::vector<size_t> original_ids;
    original_ids.reserve(source.indices.size());
    for (size_t i = 0; i < source.indices.size(); ++i) {
        if (!discarded[i]) {
            mesh.indices.push_back(source.indices[i]);
            original_ids.push_back(i);
        }
    }
    if (mesh.indices.empty())
        return false;

    struct Edge {
        int low, high;
        int face, side;
        bool forward;
    };
    std::vector<Edge> edges;
    edges.reserve(mesh.indices.size() * 3);
    for (int i = 0; i < mesh.indices.size(); ++i) {
        const auto& face = mesh.indices[i];
        for (int side = 0; side < 3; ++side) {
            const int a = face[side], b = face[(side + 1) % 3];
            if (a == b)
                return false;
            edges.push_back({std::min(a, b), std::max(a, b), i, side, a < b});
        }
    }
    std::sort(edges.begin(), edges.end(), [](const Edge& a, const Edge& b) {
        return std::tie(a.low, a.high) < std::tie(b.low, b.high);
    });
    std::vector<Vec3i32> neighbors(mesh.indices.size(), Vec3i32::Constant(-1));
    std::vector<std::pair<size_t, size_t>> contacts;
    for (size_t i = 0; i < edges.size();) {
        size_t end = i + 1;
        while (end < edges.size() && edges[end].low == edges[i].low && edges[end].high == edges[i].high)
            ++end;
        if (end - i == 2 && edges[i].forward != edges[i + 1].forward) {
            const auto& a = edges[i];
            const auto& b = edges[i + 1];
            neighbors[a.face][a.side] = b.face;
            neighbors[b.face][b.side] = a.face;
        } else if (end - i >= 4 && (end - i) % 2 == 0) {
            contacts.emplace_back(i, end);
            changed = true;
        } else {
            return false;
        }
        i = end;
    }
    if (!changed)
        return false;

    std::vector<indexed_triangle_set> parts;
    std::vector<std::vector<size_t>> part_faces;
    its_split(ItsNeighborsWrapper{mesh, std::as_const(neighbors)}, std::back_inserter(parts), &part_faces);
    std::vector<size_t> shell(mesh.indices.size());
    for (size_t part = 0; part < part_faces.size(); ++part)
        for (size_t face : part_faces[part])
            shell[face] = part;

    // Every contact must be two oppositely directed edges per shell.
    for (const auto& [begin, end] : contacts) {
        std::map<size_t, std::array<size_t, 2>> uses;
        for (size_t i = begin; i < end; ++i)
            ++uses[shell[edges[i].face]][edges[i].forward];
        for (const auto& entry : uses)
            if (entry.second != std::array<size_t, 2>{1, 1})
                return false;
    }

    indexed_triangle_set combined;
    for (size_t part = 0; part < parts.size(); ++part) {
        its_merge(combined, parts[part]);
        for (size_t face : part_faces[part])
            repaired.source_face_ids.push_back(original_ids[face]);
    }
    triangle_mesh_to_mcut(TriangleMesh(std::move(combined)), repaired);
    repaired.source_faces.assign(repaired.source_face_ids.size(), 1);
    return true;
}

// MCUT cannot seal a cut through a surface with holes (open edges), which
// scanned and AI-generated models often have. Cap every boundary loop so the
// input is closed. New faces are appended after the original ones, so face
// IDs below the original count still refer to the caller's mesh.
static bool close_open_boundaries(indexed_triangle_set& its)
{
    auto key = [](int a, int b) { return (uint64_t(uint32_t(a)) << 32) | uint32_t(b); };
    std::unordered_map<uint64_t, int> half_edges;
    half_edges.reserve(its.indices.size() * 3);
    for (const auto& face : its.indices)
        for (int side = 0; side < 3; ++side)
            ++half_edges[key(face[side], face[(side + 1) % 3])];

    // Boundary half-edges have no opposite twin. Index them by start vertex.
    std::multimap<int, int> boundary;
    for (const auto& [edge, count] : half_edges) {
        const int a = int(uint32_t(edge >> 32)), b = int(uint32_t(edge));
        if (a != b && half_edges.find(key(b, a)) == half_edges.end())
            for (int i = 0; i < count; ++i)
                boundary.emplace(a, b);
    }
    if (boundary.empty())
        return false;

    auto cap = [&its](const std::vector<int>& loop) {
        // The cap uses each boundary edge reversed, so its normals agree with the surface.
        if (loop.size() == 3) {
            its.indices.emplace_back(loop[0], loop[2], loop[1]);
            return;
        }
        Vec3d centroid = Vec3d::Zero();
        for (int v : loop)
            centroid += its.vertices[v].cast<double>();
        centroid /= double(loop.size());
        const int center = int(its.vertices.size());
        its.vertices.emplace_back(centroid.cast<float>());
        for (size_t i = 0; i < loop.size(); ++i)
            its.indices.emplace_back(loop[(i + 1) % loop.size()], loop[i], center);
    };

    bool changed = false;
    while (!boundary.empty()) {
        // Walk boundary half-edges. Holes that touch at a vertex share it, so
        // whenever the walk returns to a vertex already on the path, split off
        // that simple loop and cap it on its own.
        std::vector<int> path;
        std::unordered_map<int, size_t> position;
        auto it = boundary.begin();
        int current = it->first;
        while (it != boundary.end()) {
            position[current] = path.size();
            path.push_back(current);
            current = it->second;
            boundary.erase(it);
            if (auto seen = position.find(current); seen != position.end()) {
                std::vector<int> loop(path.begin() + seen->second, path.end());
                for (int v : loop)
                    position.erase(v);
                path.resize(seen->second);
                if (loop.size() >= 3) {
                    cap(loop);
                    changed = true;
                }
                if (path.empty())
                    break;
            }
            it = boundary.find(current);
        }
    }
    return changed;
}

// Drop faces that cannot bound a volume: faces with a repeated vertex (zero
// area, and they make neighbouring edges look non-manifold) and exact
// duplicate faces with opposite winding (zero-thickness sheets). `face_ids`
// tracks each remaining face's original index.
static bool remove_degenerate_faces(indexed_triangle_set& its, std::vector<size_t>& face_ids)
{
    std::vector<bool> discard(its.indices.size(), false);
    bool changed = false;
    using FaceKey = std::array<int, 3>;
    std::vector<std::pair<FaceKey, size_t>> sorted;
    sorted.reserve(its.indices.size());
    for (size_t i = 0; i < its.indices.size(); ++i) {
        const auto& f = its.indices[i];
        if (f[0] == f[1] || f[1] == f[2] || f[2] == f[0]) {
            discard[i] = changed = true;
            continue;
        }
        FaceKey key{f[0], f[1], f[2]};
        std::sort(key.begin(), key.end());
        sorted.emplace_back(key, i);
    }
    std::sort(sorted.begin(), sorted.end());
    auto parity = [&its](size_t id) {
        const auto& f = its.indices[id];
        return (f[0] < f[1]) ^ (f[1] < f[2]) ^ (f[2] < f[0]);
    };
    for (size_t i = 0; i < sorted.size();) {
        size_t end = i + 1;
        while (end < sorted.size() && sorted[end].first == sorted[i].first)
            ++end;
        // Cancel opposite-winding pairs; a same-winding copy is a plain duplicate.
        std::vector<size_t> pos, neg;
        for (size_t j = i; j < end; ++j)
            (parity(sorted[j].second) ? pos : neg).push_back(sorted[j].second);
        const size_t pairs = std::min(pos.size(), neg.size());
        for (size_t j = 0; j < pairs; ++j)
            discard[pos[j]] = discard[neg[j]] = changed = true;
        // Of any unpaired copies, keep one.
        for (size_t j = pairs + 1; j < pos.size(); ++j)
            discard[pos[j]] = changed = true;
        for (size_t j = pairs + 1; j < neg.size(); ++j)
            discard[neg[j]] = changed = true;
        i = end;
    }
    if (!changed)
        return false;
    size_t out = 0;
    for (size_t i = 0; i < its.indices.size(); ++i)
        if (!discard[i]) {
            its.indices[out] = its.indices[i];
            face_ids[out] = face_ids[i];
            ++out;
        }
    its.indices.resize(out);
    face_ids.resize(out);
    return true;
}

// Make a boolean input as close to a closed manifold as cheaply possible.
// Returns false if the mesh was already clean (and leaves the outputs empty).
static bool prepare_boolean_input(const indexed_triangle_set& in, indexed_triangle_set& out, std::vector<size_t>& face_ids)
{
    out = in;
    face_ids.resize(in.indices.size());
    std::iota(face_ids.begin(), face_ids.end(), size_t(0));
    bool changed = remove_degenerate_faces(out, face_ids);
    if (its_num_open_edges(out) > 0 && close_open_boundaries(out)) {
        // Hole caps have no original face.
        face_ids.resize(out.indices.size(), no_source_face);
        changed = true;
    }
    if (!changed) {
        out = indexed_triangle_set{};
        face_ids.clear();
    }
    return changed;
}

bool make_boolean(const TriangleMesh& src_mesh_in, const TriangleMesh& cut_mesh_in, BooleanResult& result, const std::string& boolean_opts)
{
    result = BooleanResult{};
    std::optional<TriangleMesh> clean_src, clean_cut;
    std::vector<size_t> src_ids, cut_ids;
    {
        indexed_triangle_set its;
        if (prepare_boolean_input(src_mesh_in.its, its, src_ids))
            clean_src.emplace(std::move(its));
    }
    {
        indexed_triangle_set its;
        if (prepare_boolean_input(cut_mesh_in.its, its, cut_ids))
            clean_cut.emplace(std::move(its));
    }
    const TriangleMesh& src_mesh = clean_src ? *clean_src : src_mesh_in;
    const TriangleMesh& cut_mesh = clean_cut ? *clean_cut : cut_mesh_in;
    if (src_mesh.empty() && !src_mesh_in.empty() && boolean_opts != "UNION" && boolean_opts != "B_NOT_A")
        return true; // Nothing but degenerate faces: an empty result.

    if (boolean_opts == "A_NOT_B" && subtracts_entire_source(src_mesh, cut_mesh))
        return true;
    McutMesh srcMesh, cutMesh;
    triangle_mesh_to_mcut(src_mesh, srcMesh);
    triangle_mesh_to_mcut(cut_mesh, cutMesh);
    srcMesh.source_faces.assign(srcMesh.faceSizesArray.size(), 1);
    cutMesh.source_faces.assign(cutMesh.faceSizesArray.size(), 0);
    if (clean_src) {
        srcMesh.source_face_ids = src_ids;
    } else {
        srcMesh.source_face_ids.resize(srcMesh.faceSizesArray.size());
        std::iota(srcMesh.source_face_ids.begin(), srcMesh.source_face_ids.end(), size_t(0));
    }
    cutMesh.source_face_ids.assign(cutMesh.faceSizesArray.size(), no_source_face);
    if (boolean_opts == "A_NOT_B" || boolean_opts == "INTERSECTION") {
        McutMesh repaired;
        if (prepare_difference_source(src_mesh.its, repaired)) {
            // Its face IDs index src_mesh; map them back to the caller's faces.
            if (clean_src)
                for (size_t& id : repaired.source_face_ids)
                    id = src_ids[id];
            srcMesh = std::move(repaired);
        }
    }
    if (!do_boolean(srcMesh, cutMesh, boolean_opts)) {
        result.failure = BooleanFailure::OperationFailed;
        return false;
    }
    result.mesh = mcut_to_triangle_mesh(srcMesh);
    result.source_faces = std::move(srcMesh.source_faces);
    result.source_face_ids = std::move(srcMesh.source_face_ids);
    const bool valid_result = result.source_faces.size() == result.mesh.its.indices.size() &&
                              result.source_face_ids.size() == result.mesh.its.indices.size();
    result.failure = valid_result ? BooleanFailure::None : BooleanFailure::OperationFailed;
    return valid_result;
}

void make_boolean(const TriangleMesh &src_mesh, const TriangleMesh &cut_mesh, std::vector<TriangleMesh> &dst_mesh, const std::string &boolean_opts)
{
    BooleanResult result;
    if (!make_boolean(src_mesh, cut_mesh, result, boolean_opts) || result.mesh.empty())
        return;
    dst_mesh.push_back(std::move(result.mesh));
}

} // namespace mcut


} // namespace MeshBoolean
} // namespace Slic3r
