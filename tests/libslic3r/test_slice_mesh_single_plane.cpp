#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>

#include <libslic3r/TriangleMesh.hpp>
#include <libslic3r/TriangleMeshSlicer.hpp>
#include <libslic3r/Geometry.hpp>

using namespace Slic3r;

TEST_CASE("Multi-plane slicing preserves directed contours across batches", "[TriangleMeshSlicer]")
{
    // A parallel slice can start the same closed contour at a different vertex.
    auto normalize = [](Polygons &layer) {
        for (auto &polygon : layer) {
            auto &pts = polygon.points;
            auto first = std::min_element(pts.begin(), pts.end(), [](const Point &a, const Point &b) {
                return a.x() == b.x() ? a.y() < b.y() : a.x() < b.x();
            });
            std::rotate(pts.begin(), first, pts.end());
        }
    };
    const std::vector<float> zs{-1.f, 0.f, 0.05f, 2.f, 9.75f, 10.f, 11.f};
    const MeshSlicingParams params;
    // Use exactly representable XY coordinates so the single-plane and multi-plane
    // scaling paths agree even before rounding to integer contour coordinates.
    auto cylinder = its_make_cylinder(5., 10., 2 * PI / 1025);
    for (auto &vertex : cylinder.vertices) {
        vertex.x() = std::round(vertex.x() * 64.f) / 64.f;
        vertex.y() = std::round(vertex.y() * 64.f) / 64.f;
    }
    for (const auto &mesh : {its_make_cube(10., 10., 10.), cylinder}) {
        auto layers = slice_mesh(mesh, zs, params);
        REQUIRE(layers.size() == zs.size());
        for (size_t i = 0; i < zs.size(); ++i) {
            CAPTURE(i);
            auto expected = detail::slice_mesh_single_plane_reference(mesh, zs[i], params);
            normalize(expected);
            normalize(layers[i]);
            REQUIRE(layers[i].size() == expected.size());
            for (size_t j = 0; j < expected.size(); ++j)
                REQUIRE(layers[i][j].points == expected[j].points);
        }
    }
}

TEST_CASE("Multi-plane slicing throughput", "[.benchmark][TriangleMeshSlicer]")
{
    for (bool sphere : {true, false}) {
        const auto mesh = sphere ? its_make_sphere(50., 2 * PI / 600) : its_make_cylinder(50., 100., 2 * PI / 1200);
        std::vector<float> zs;
        for (int i = 0; i < 500; ++i)
            zs.push_back((i + 0.5f) * 0.2f - (sphere ? 50.f : 0.f));
        std::vector<double> times;
        for (int run = 0; run < 10; ++run) {
            const auto start = std::chrono::steady_clock::now();
            const auto layers = slice_mesh(mesh, zs, MeshSlicingParams{});
            const std::chrono::duration<double, std::milli> elapsed = std::chrono::steady_clock::now() - start;
            if (run > 0)
                times.push_back(elapsed.count());
            REQUIRE(layers.size() == zs.size());
            REQUIRE(std::all_of(layers.begin(), layers.end(), [](const Polygons &layer) { return layer.size() == 1; }));
        }
        std::sort(times.begin(), times.end());
        std::cout << (sphere ? "Sphere" : "Cylinder") << " median " << times[times.size() / 2] << " ms\n";
    }
}

static void require_same_slices(const indexed_triangle_set &its, const Transform3d &trafo)
{
    MeshSlicingParams params;
    params.trafo = trafo;
    TriangleMesh mesh(its);
    BoundingBoxf3 bb = mesh.transformed_bounding_box(trafo);
    const int     steps = 37;
    for (int i = -1; i <= steps + 1; ++ i) {
        float z = float(bb.min.z() + (bb.max.z() - bb.min.z()) * double(i) / double(steps));
        Polygons expected = detail::slice_mesh_single_plane_reference(its, z, params);
        Polygons actual   = slice_mesh(its, z, params);
        REQUIRE(actual.size() == expected.size());
        for (size_t j = 0; j < actual.size(); ++ j)
            REQUIRE(actual[j].points == expected[j].points);
    }
    // Planes exactly through vertices.
    for (size_t i = 0; i < its.vertices.size(); i += std::max<size_t>(1, its.vertices.size() / 20)) {
        float z = trafo.matrix().isIdentity() ? its.vertices[i].z() : float((trafo * its.vertices[i].cast<double>()).z());
        Polygons expected = detail::slice_mesh_single_plane_reference(its, z, params);
        Polygons actual   = slice_mesh(its, z, params);
        REQUIRE(actual.size() == expected.size());
        for (size_t j = 0; j < actual.size(); ++ j)
            REQUIRE(actual[j].points == expected[j].points);
    }
}

TEST_CASE("Single plane slice_mesh matches reference implementation", "[TriangleMeshSlicer]")
{
    std::vector<std::pair<std::string, indexed_triangle_set>> meshes {
        { "cube",     its_make_cube(20., 20., 20.) },
        { "cylinder", its_make_cylinder(10., 30.) },
        { "sphere",   its_make_sphere(15., PI / 40.) },
        { "cone",     its_make_cone(12., 25.) },
    };
    // Two disjoint parts in one mesh.
    {
        indexed_triangle_set two = its_make_sphere(8., PI / 20.);
        indexed_triangle_set cube = its_make_cube(10., 10., 10.);
        its_translate(cube, Vec3f(30.f, 0.f, -5.f));
        its_merge(two, cube);
        meshes.emplace_back("two_parts", std::move(two));
    }

    Transform3d rotated = Geometry::assemble_transform(Vec3d(3., -7., 11.), Vec3d(0.4, -0.3, 1.1), Vec3d(1.2, 0.8, 1.5));
    Transform3d mirrored = Geometry::assemble_transform(Vec3d(-2., 5., 1.), Vec3d(0.2, 0.5, -0.7), Vec3d(1., 1., 1.), Vec3d(-1., 1., 1.));
    Transform3d mirrored_z = Geometry::assemble_transform(Vec3d::Zero(), Vec3d(0., 0., 0.3), Vec3d(1., 1., 1.), Vec3d(1., 1., -1.));

    for (const auto &[name, its] : meshes) {
        SECTION(name + " identity")   { require_same_slices(its, Transform3d::Identity()); }
        SECTION(name + " rotated")    { require_same_slices(its, rotated); }
        SECTION(name + " mirrored")   { require_same_slices(its, mirrored); }
        SECTION(name + " mirrored z") { require_same_slices(its, mirrored_z); }
    }
}
