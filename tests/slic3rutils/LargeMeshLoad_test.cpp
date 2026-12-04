#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <chrono>
#include <iostream>
#include <memory>
#include <thread>

#include "slic3r/pchheader.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/GLModel.hpp"
#include "slic3r/GUI/MeshUtils.hpp"

using namespace Slic3r;

namespace {

// A sphere with about 1.1M triangles, the size of mesh these timings are about.
indexed_triangle_set dense_sphere() { return its_make_sphere(10., PI / 520.); }

template<class Fn> double time_ms(Fn&& fn)
{
    const auto start = std::chrono::steady_clock::now();
    fn();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

} // namespace

TEST_CASE("Mesh buffers hold one vertex per triangle corner with the face normal", "[GLModel][fast]")
{
    // Large enough that the buffer is filled in more than one block.
    const indexed_triangle_set its = its_make_sphere(10., PI / 120.);
    REQUIRE(its.indices.size() > 20000);

    GUI::GLModel model;
    model.init_from(its);
    const GUI::GLModel::Geometry& geometry = model.get_geometry();

    REQUIRE(geometry.vertices_count() == 3 * its.indices.size());
    REQUIRE(geometry.indices_count() == 3 * its.indices.size());

    BoundingBoxf3 expected_box;
    for (size_t facet = 0; facet < its.indices.size(); ++facet) {
        const stl_vertex corners[3] = { its.vertices[its.indices[facet][0]], its.vertices[its.indices[facet][1]],
                                        its.vertices[its.indices[facet][2]] };
        const stl_vertex normal = face_normal_normalized(corners);
        for (size_t corner = 0; corner < 3; ++corner) {
            const size_t id = 3 * facet + corner;
            REQUIRE(geometry.extract_position_3(id) == corners[corner]);
            REQUIRE(geometry.extract_normal_3(id) == normal);
            REQUIRE(geometry.extract_index(id) == id);
            expected_box.merge(corners[corner].cast<double>());
        }
    }
    REQUIRE(model.get_bounding_box().min == expected_box.min);
    REQUIRE(model.get_bounding_box().max == expected_box.max);
}

TEST_CASE("Picking still hits a dense mesh", "[MeshRaycaster][fast]")
{
    auto mesh = std::make_shared<const TriangleMesh>(its_make_sphere(10., PI / 120.));
    GUI::MeshRaycaster raycaster(mesh);

    // A ray down the Z axis enters the sphere at its top.
    const std::vector<AABBMesh::hit_result> hits = raycaster.get_aabb_mesh().query_ray_hits(Vec3d(0., 0., 50.), Vec3d(0., 0., -1.));
    REQUIRE(!hits.empty());
    REQUIRE_THAT(hits.front().position().z(), Catch::Matchers::WithinAbs(10., 0.05));
}

TEST_CASE("Simplified display meshes are built in the background and shared by all copies", "[GLVolume][fast]")
{
    Model        model;
    ModelObject* object = model.add_object();
    object->add_volume(TriangleMesh(its_make_sphere(10., PI / 100.)));
    object->add_instance();
    object->add_instance();

    GLVolumeCollection volumes;
    volumes.load_object_volume(object, 0, 0, 0, "volume", false, false, false, true, true);
    volumes.load_object_volume(object, 0, 0, 1, "volume", false, false, false, true, true);
    REQUIRE(volumes.volumes.size() == 2);
    const GLVolume& first  = *volumes.volumes[0];
    const GLVolume& second = *volumes.volumes[1];
    REQUIRE(first.m_modelMiddle == second.m_modelMiddle);
    REQUIRE(first.m_modelSmall == second.m_modelSmall);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while ((!first.m_lodMiddleReady->load() || !first.m_lodSmallReady->load()) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    REQUIRE(first.m_lodMiddleReady->load());
    REQUIRE(first.m_lodSmallReady->load());

    const size_t full_vertices   = first.model.get_geometry().vertices_count();
    const size_t middle_vertices = first.m_modelMiddle->get_geometry().vertices_count();
    const size_t small_vertices  = first.m_modelSmall->get_geometry().vertices_count();
    REQUIRE(middle_vertices > 0);
    REQUIRE(middle_vertices < full_vertices);
    REQUIRE(small_vertices > 0);
    REQUIRE(small_vertices <= middle_vertices);
}

// Not run by default: these print timings for a dense mesh. Run with
//   slic3rutils_tests "[perf]"
TEST_CASE("Time loading a dense mesh into the 3D scene", "[.][perf]")
{
    const indexed_triangle_set its = dense_sphere();
    std::cout << "Triangles: " << its.indices.size() << std::endl;
    auto mesh = std::make_shared<const TriangleMesh>(its);

    double raycaster_ms = time_ms([&] { GUI::MeshRaycaster raycaster(mesh); });
    std::cout << "MeshRaycaster build: " << raycaster_ms << " ms" << std::endl;

    double buffer_ms = time_ms([&] {
        GUI::GLModel model;
        model.init_from(its);
    });
    std::cout << "GLModel::init_from: " << buffer_ms << " ms" << std::endl;

    // What the UI thread spends to show four copies of the object, simplified display meshes included.
    Model         model;
    ModelObject*  object = model.add_object();
    object->add_volume(TriangleMesh(its));
    for (int i = 0; i < 4; ++i)
        object->add_instance();

    GLVolumeCollection volumes;
    double             load_ms = time_ms([&] {
        for (int instance = 0; instance < 4; ++instance)
            volumes.load_object_volume(object, 0, 0, instance, "volume", false, false, false, true, true);
    });
    std::cout << "load_object_volume x4: " << load_ms << " ms" << std::endl;
}
