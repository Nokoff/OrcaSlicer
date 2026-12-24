#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <thread>

#include <cmath>
#include <random>

#include "mcut/internal/tpool.h"
#include "libslic3r/BrushStroke.hpp"
#include "libslic3r/MeshBoolean.hpp"

using namespace Slic3r;
using Catch::Approx;

namespace {

// Stroke points as the Mesh Boolean brush records them on a bumpy surface:
// spaced about 0.3 brush radii apart, each lifted by surface noise.
std::vector<Vec3d> bumpy_stroke(const std::vector<Vec3d> &guide, double spacing, double bump, unsigned seed)
{
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> noise(-bump, bump);
    std::vector<Vec3d> stroke;
    for (size_t i = 0; i + 1 < guide.size(); ++i) {
        const Vec3d delta = guide[i + 1] - guide[i];
        const int   steps = std::max(1, int(std::ceil(delta.norm() / spacing)));
        for (int s = 0; s < steps; ++s)
            stroke.push_back(guide[i] + delta * (double(s) / steps) + Vec3d(noise(rng), noise(rng), noise(rng)));
    }
    stroke.push_back(guide.back());
    return stroke;
}

void require_clean_cutters(const std::vector<TriangleMesh> &cutters)
{
    REQUIRE_FALSE(cutters.empty());
    for (const TriangleMesh &cutter : cutters) {
        REQUIRE_FALSE(cutter.empty());
        CHECK(its_volume(cutter.its) > 0.);
        CHECK_FALSE(MeshBoolean::cgal::does_self_intersect(cutter));
    }
}

// The doubling-back zigzag, tighter than the 3 mm brush.
std::vector<Vec3d> zigzag_stroke()
{
    return bumpy_stroke({ Vec3d(0, 0, 0), Vec3d(10, 0, 0), Vec3d(1, 2, 0), Vec3d(10, 4, 0) }, 0.9, 0.2, 7);
}

} // namespace

TEST_CASE("Brush stroke on a bumpy surface gives one clean cutter", "[MeshBoolean][Brush]")
{
    const double radius = 3.;
    for (unsigned seed = 1; seed <= 5; ++seed) {
        DYNAMIC_SECTION("seed " << seed) {
            // Before smoothing, the tube followed every bump and crossed itself,
            // which is what made the Boolean fail.
            const std::vector<Vec3d> stroke = bumpy_stroke({ Vec3d(0, 0, 0), Vec3d(12, 9, 2) }, 0.9, 0.8, seed);
            const std::vector<TriangleMesh> cutters = make_brush_stroke_cutters(stroke, radius);
            require_clean_cutters(cutters);
            CHECK(cutters.size() == 1);
        }
    }
}

TEST_CASE("Brush stroke that doubles back is split into clean pieces", "[MeshBoolean][Brush]")
{
    const double radius = 3.;
    const std::vector<Vec3d> stroke = zigzag_stroke();
    REQUIRE(MeshBoolean::cgal::does_self_intersect(
        TriangleMesh(its_make_brush_tube(smooth_brush_path(stroke, radius), radius))));
    const std::vector<TriangleMesh> cutters = make_brush_stroke_cutters(stroke, radius);
    require_clean_cutters(cutters);
    CHECK(cutters.size() >= 2);
}

TEST_CASE("Brush pieces subtract from a part in turn", "[MeshBoolean][Brush]")
{
    // A 20 mm cube with the zigzag stroke on its top face.
    TriangleMesh cube = make_cube(20., 20., 20.);
    std::vector<Vec3d> stroke = zigzag_stroke();
    for (Vec3d &p : stroke)
        p += Vec3d(5., 8., 20.);
    const std::vector<TriangleMesh> cutters = make_brush_stroke_cutters(stroke, 3.);
    REQUIRE(cutters.size() >= 2);

    MeshBoolean::mcut::BooleanResult result;
    REQUIRE(subtract_brush_cutters(cube, cutters, result));
    REQUIRE_FALSE(result.mesh.empty());
    CHECK(its_volume(result.mesh.its) < its_volume(cube.its) - 1.);
    REQUIRE(result.source_faces.size() == result.mesh.its.indices.size());
    REQUIRE(result.source_face_ids.size() == result.mesh.its.indices.size());
    size_t from_source = 0, from_cutter = 0;
    for (size_t face = 0; face < result.source_faces.size(); ++face) {
        if (result.source_faces[face]) {
            ++from_source;
            CHECK(result.source_face_ids[face] < cube.its.indices.size());
        } else {
            ++from_cutter;
        }
    }
    CHECK(from_source > 0);
    CHECK(from_cutter > 0);
}

TEST_CASE("Random wiggly brush strokes cut a part", "[MeshBoolean][Brush]")
{
    const TriangleMesh cube = make_cube(30., 30., 30.);
    for (unsigned seed = 1; seed <= 12; ++seed) {
        DYNAMIC_SECTION("seed " << seed) {
            // A scribble across the top face: random corners, bumpy samples.
            std::mt19937 rng(seed);
            std::uniform_real_distribution<double> xy(6., 24.);
            std::vector<Vec3d> guide;
            for (int i = 0; i < 5; ++i)
                guide.emplace_back(xy(rng), xy(rng), 30.);
            const double radius = 1.5 + double(seed % 4);
            const std::vector<TriangleMesh> cutters = make_brush_stroke_cutters(bumpy_stroke(guide, 0.3 * radius, 0.4, seed), radius);
            require_clean_cutters(cutters);
            MeshBoolean::mcut::BooleanResult result;
            REQUIRE(subtract_brush_cutters(cube, cutters, result));
            REQUIRE_FALSE(result.mesh.empty());
            CHECK(its_volume(result.mesh.its) < its_volume(cube.its) - 1.);
            CHECK(result.source_faces.size() == result.mesh.its.indices.size());
        }
    }
}

TEST_CASE("Brush click makes a sphere at the clicked point", "[MeshBoolean][Brush]")
{
    const std::vector<TriangleMesh> cutters = make_brush_stroke_cutters({ Vec3d(5, 6, 7) }, 2.);
    require_clean_cutters(cutters);
    REQUIRE(cutters.size() == 1);
    CHECK((cutters.front().bounding_box().center() - Vec3d(5, 6, 7)).norm() < 0.1);
}

TEST_CASE("Smoothed brush path stays near the stroke ends", "[MeshBoolean][Brush]")
{
    const std::vector<Vec3d> stroke = bumpy_stroke({ Vec3d(0, 0, 0), Vec3d(20, 0, 0) }, 0.9, 0.5, 3);
    const std::vector<Vec3d> path   = smooth_brush_path(stroke, 3.);
    REQUIRE(path.size() >= 2);
    // Ends move inward by less than the brush radius, so the cut still reaches them.
    CHECK((path.front() - stroke.front()).norm() < 1.5);
    CHECK((path.back() - stroke.back()).norm() < 1.5);
}

TEST_CASE("Brush cut and removed piece add up to the source", "[MeshBoolean][Brush]")
{
    const TriangleMesh cube = make_cube(20., 20., 20.);
    std::vector<Vec3d> stroke = zigzag_stroke();
    for (Vec3d &p : stroke)
        p += Vec3d(5., 8., 20.);
    const std::vector<TriangleMesh> cutters = make_brush_stroke_cutters(stroke, 3.);
    REQUIRE(cutters.size() >= 2);

    MeshBoolean::mcut::BooleanResult rest, removed;
    REQUIRE(subtract_brush_cutters(cube, cutters, rest));
    REQUIRE(intersect_brush_cutters(cube, cutters, removed));
    CHECK(its_volume(removed.mesh.its) > 1.);
    CHECK(its_volume(rest.mesh.its) + its_volume(removed.mesh.its) == Approx(its_volume(cube.its)).epsilon(1e-3));
    REQUIRE(removed.source_faces.size() == removed.mesh.its.indices.size());
    REQUIRE(removed.source_face_ids.size() == removed.mesh.its.indices.size());
    size_t from_source = 0;
    for (size_t face = 0; face < removed.source_faces.size(); ++face)
        if (removed.source_faces[face]) {
            ++from_source;
            CHECK(removed.source_face_ids[face] < cube.its.indices.size());
        }
    CHECK(from_source > 0);
    CHECK_FALSE(difference_left_source_unchanged(cube, rest));
}

TEST_CASE("One cutter cuts both a body and the lettering standing on it", "[MeshBoolean]")
{
    using namespace MeshBoolean::mcut;
    const TriangleMesh body = make_cube(40., 20., 10.);
    // Two separate letters in one part, sunk 0.5 mm into the top of the body.
    indexed_triangle_set letters;
    for (double x : { 5., 25. }) {
        TriangleMesh letter = make_cube(8., 8., 2.);
        letter.translate(float(x), 6.f, 9.5f);
        its_merge(letters, letter.its);
    }
    const TriangleMesh text(std::move(letters));

    // Cuts through the body and takes the whole first letter.
    TriangleMesh cutter = make_cube(16., 30., 30.);
    cutter.translate(-1.f, -5.f, -5.f);

    BooleanResult rest, removed;
    REQUIRE(make_boolean(body, cutter, rest, "A_NOT_B"));
    CHECK(its_volume(rest.mesh.its) == Approx(25. * 20. * 10.).epsilon(1e-3));
    CHECK_FALSE(difference_left_source_unchanged(body, rest));
    REQUIRE(intersect_brush_cutters(body, { cutter }, removed));
    CHECK(its_volume(removed.mesh.its) == Approx(15. * 20. * 10.).epsilon(1e-3));

    // A whole letter goes without any new wall, which must still count as a change.
    REQUIRE(make_boolean(text, cutter, rest, "A_NOT_B"));
    CHECK(its_volume(rest.mesh.its) == Approx(8. * 8. * 2.).epsilon(1e-3));
    CHECK_FALSE(difference_left_source_unchanged(text, rest));
    REQUIRE(intersect_brush_cutters(text, { cutter }, removed));
    CHECK(its_volume(removed.mesh.its) == Approx(8. * 8. * 2.).epsilon(1e-3));
}

TEST_CASE("A cutter that misses a part leaves it unchanged", "[MeshBoolean]")
{
    using namespace MeshBoolean::mcut;
    // An L shape: its bounds contain the cutter, its material does not.
    TriangleMesh upright = make_cube(5., 20., 20.);
    TriangleMesh foot    = make_cube(10., 20., 5.);
    foot.translate(10.f, 0.f, 0.f);
    indexed_triangle_set its = upright.its;
    its_merge(its, foot.its);
    const TriangleMesh part(std::move(its));
    TriangleMesh cutter = make_cube(4., 4., 4.);
    cutter.translate(12.f, 8.f, 12.f);

    BooleanResult rest, removed;
    REQUIRE(make_boolean(part, cutter, rest, "A_NOT_B"));
    CHECK(difference_left_source_unchanged(part, rest));
    REQUIRE(intersect_brush_cutters(part, { cutter }, removed));
    CHECK(removed.mesh.empty());
}

// A lost wake-up left the cutting library waiting for itself, and the application frozen in the middle of a cut.
TEST_CASE("Jobs handed to the mesh cutting threads are never missed", "[MeshBoolean]")
{
    constexpr int          jobs = 200000;
    std::atomic<bool>      done{false};
    std::atomic<int>       last_job{-1};
    thread_safe_queue<int> queue;
    queue.set_done_ptr(&done);

    std::thread worker([&] {
        while (!done) {
            int job = -1;
            if (!queue.try_pop(job))
                queue.wait_and_pop(job);
            if (!done)
                last_job = job;
        }
    });

    bool missed = false;
    for (int job = 0; job < jobs && !missed; ++job) {
        queue.push(job);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (last_job != job && !missed)
            missed = std::chrono::steady_clock::now() > deadline;
    }
    done = true;
    queue.disrupt_wait_for_data();
    worker.join();
    CHECK_FALSE(missed);
}
