#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <random>
#include <set>
#include <vector>

#include <tbb/global_control.h>
#include <cereal/archives/binary.hpp>
#include <cereal/types/vector.hpp>
#include <sstream>

#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Utils.hpp"

using namespace Slic3r;

namespace {

indexed_triangle_set painting_grid(int side)
{
    indexed_triangle_set its;
    for (int y = 0; y <= side; ++y)
        for (int x = 0; x <= side; ++x)
            its.vertices.emplace_back(float(x), float(y), 0.f);
    for (int y = 0; y < side; ++y)
        for (int x = 0; x < side; ++x) {
            const int a = y * (side + 1) + x;
            its.indices.emplace_back(a, a + 1, a + side + 1);
            its.indices.emplace_back(a + side + 1, a + 1, a + side + 2);
        }
    return its;
}

class PaintingUpdateSelector : public TriangleSelector
{
public:
    using TriangleSelector::TriangleSelector;
    std::set<int> touched_facets;

    // Reproduce the former exact-sized storage for the opt-in first-stroke benchmark.
    void discard_subdivision_headroom()
    {
        m_triangles.shrink_to_fit();
        m_vertices.shrink_to_fit();
    }

    // Mirror the renderer's traversal of a stable original triangle and its leaves.
    std::vector<float> render_data(int facet_idx) const
    {
        std::vector<float> data;
        append_render_data(facet_idx, data);
        return data;
    }

    bool cached_neighbors_match_fresh()
    {
        const auto  fresh  = this->precompute_all_neighbors();
        const auto& cached = this->all_neighbors();
        return cached.first == fresh.first && cached.second == fresh.second;
    }

    // The original one bit at a time encoder, which defines the storage format.
    TriangleSplittingData serialize_reference() const
    {
        TriangleSplittingData data;
        for (int i = 0; i < m_orig_size_indices; ++i)
            if (m_triangles[i].is_split() || m_triangles[i].get_state() != EnforcerBlockerType::NONE) {
                data.triangles_to_split.emplace_back(i, int(data.bitstream.size()));
                append_reference(i, data);
            }
        return data;
    }

    size_t leaf_count() const
    {
        size_t count = 0;
        for (const Triangle& triangle : m_triangles)
            if (triangle.valid() && !triangle.is_split())
                ++count;
        return count;
    }

protected:
    void on_triangle_painted(int facet_idx) override { touched_facets.insert(facet_idx); }

private:
    void append_reference(int facet_idx, TriangleSplittingData& data) const
    {
        const auto      push        = [&data](int value, int num_bits) {
            for (int bit = 0; bit < num_bits; ++bit)
                data.bitstream.push_back((value >> bit) & 1);
        };
        const Triangle& triangle    = m_triangles[facet_idx];
        const int       split_sides = triangle.number_of_split_sides();
        push(split_sides, 2);
        if (split_sides != 0) {
            push(triangle.special_side(), 2);
            for (int child = split_sides; child >= 0; --child)
                append_reference(triangle.children[child], data);
            return;
        }
        int state = int(triangle.get_state());
        data.used_states[state] = true;
        if (state < 3) {
            push(state, 2);
            return;
        }
        push(3, 2);
        for (state -= 3; state >= 15; state -= 15)
            push(15, 4);
        push(state, 4);
    }

    void append_render_data(int facet_idx, std::vector<float>& data) const
    {
        const Triangle& triangle = m_triangles[facet_idx];
        if (!triangle.valid())
            return;
        if (triangle.is_split()) {
            for (int i = 0; i <= triangle.number_of_split_sides(); ++i)
                append_render_data(triangle.children[i], data);
            return;
        }
        data.push_back(float(triangle.get_state()));
        for (int vertex_idx : triangle.verts_idxs) {
            const Vec3f& vertex = m_vertices[vertex_idx].v;
            data.insert(data.end(), {vertex.x(), vertex.y(), vertex.z()});
        }
    }
};

void paint_grid_cell(TriangleSelector& selector, int side, int x, int y, EnforcerBlockerType state, bool splitting = true)
{
    const Vec3f hit(float(x) + 0.25f, float(y) + 0.25f, 0.f);
    auto        cursor = TriangleSelector::SinglePointCursor::cursor_factory(hit, Vec3f(0.f, 0.f, 100.f), 0.6f, TriangleSelector::SPHERE,
                                                                             Transform3d::Identity(), TriangleSelector::ClippingPlane());
    selector.select_patch(2 * (y * side + x), std::move(cursor), state, Transform3d::Identity(), splitting);
}

} // namespace

TEST_CASE("Paint export preserves hexadecimal nibble order and triangle boundaries", "[PaintingSave]")
{
    TriangleSelector::TriangleSplittingData data;
    data.triangles_to_split.emplace_back(2, 0);
    data.triangles_to_split.emplace_back(7, 64);
    // First triangle contains every hex digit; the second is a large split tree payload.
    constexpr size_t digits = 65536;
    for (size_t i = 0; i < 16 + digits; ++i)
        for (int bit = 0; bit < 4; ++bit)
            data.bitstream.push_back(((i % 16) >> bit) & 1);

    Model        model;
    ModelVolume* volume     = model.add_object()->add_volume(TriangleMesh(painting_grid(1)));
    auto&        annotation = volume->mmu_segmentation_facets;
    annotation.set_data(std::move(data));
    CHECK(annotation.get_triangle_as_string(0).empty());
    CHECK(annotation.get_triangle_as_string(3).empty());
    CHECK(annotation.get_triangle_as_string(8).empty());
    CHECK(annotation.get_triangle_as_string(2) == "FEDCBA9876543210");
    std::string expected;
    for (size_t i = 0; i < digits / 16; ++i)
        expected += "FEDCBA9876543210";
    CHECK(annotation.get_triangle_as_string(7) == expected);
}

TEST_CASE("Imported painting collapses only uniformly colored subtrees", "[TriangleSelector][PaintingSave][PaintingCompaction]")
{
    const auto uniform_tree = [](std::string leaf, int depth, char split_code, int children) {
        for (int level = 0; level < depth; ++level) {
            std::string parent;
            for (int child = 0; child < children; ++child)
                parent += leaf;
            parent += split_code;
            leaf = std::move(parent);
        }
        return leaf;
    };
    Model model;
    auto& annotation = model.add_object()->add_volume(TriangleMesh(painting_grid(3)))->mmu_segmentation_facets;
    const std::vector<std::pair<std::string, std::string>> cases = {
        {uniform_tree("8", 6, '3', 4), "8"},
        {uniform_tree("4", 5, '9', 2), "4"},
        {uniform_tree("0", 4, '6', 3), "0"},
        {uniform_tree("0C", 4, '3', 4), "0C"},
        {uniform_tree("0FC", 3, '2', 3), "0FC"},
        {"88483", "88483"},
        {uniform_tree("8", 3, '3', 4) + "4" + uniform_tree("8", 2, '3', 4) + "83", "84883"},
        // Different extended states must remain distinct.
        {"0C1C0C1C3", "0C1C0C1C3"},
    };
    int facet = 0;
    for (const auto& [input, expected] : cases) {
        annotation.set_triangle_from_string(facet, input);
        CHECK(annotation.get_triangle_as_string(facet) == expected);
        ++facet;
    }
    const auto& states = annotation.get_data().used_states;
    CHECK(states[0]);
    CHECK(states[1]);
    CHECK(states[2]);
    CHECK(states[3]);
    CHECK(states[4]);
    CHECK(states[18]);

    // Compaction is stable across saving and loading, including offsets between original facets.
    Model roundtrip_model;
    auto& roundtrip = roundtrip_model.add_object()->add_volume(TriangleMesh(painting_grid(3)))->mmu_segmentation_facets;
    for (int i = 0; i < facet; ++i)
        roundtrip.set_triangle_from_string(i, annotation.get_triangle_as_string(i));
    CHECK(roundtrip.get_data() == annotation.get_data());
}

TEST_CASE("Compacted imported paint remains editable by a circle brush", "[TriangleSelector][PaintingUpdates][PaintingCompaction]")
{
    TriangleMesh mesh(painting_grid(1));
    Model        model;
    auto&        annotation = model.add_object()->add_volume(mesh)->mmu_segmentation_facets;
    annotation.set_triangle_from_string(0, "888838888388883888833");
    REQUIRE(annotation.get_triangle_as_string(0) == "8");
    annotation.set_triangle_from_string(1, "4");
    PaintingUpdateSelector selector(mesh);
    selector.deserialize(annotation.get_data(), false);
    CHECK(selector.leaf_count() == 2);
    CHECK(selector.num_facets(EnforcerBlockerType::Extruder2) == 1);
    CHECK(selector.num_facets(EnforcerBlockerType::Extruder1) == 1);

    auto cursor = TriangleSelector::SinglePointCursor::cursor_factory(Vec3f(0.25f, 0.25f, 0.f), Vec3f(0.25f, 0.25f, 100.f), 0.15f,
                                                                      TriangleSelector::CIRCLE, Transform3d::Identity(),
                                                                      TriangleSelector::ClippingPlane());
    selector.select_patch(0, std::move(cursor), EnforcerBlockerType::Extruder3, Transform3d::Identity(), true);
    CHECK(selector.num_facets(EnforcerBlockerType::Extruder3) > 0);
    CHECK(selector.num_facets(EnforcerBlockerType::Extruder2) > 0);
    CHECK(selector.num_facets(EnforcerBlockerType::Extruder1) == 1);
    PaintingUpdateSelector restored(mesh);
    restored.deserialize(selector.serialize(), false);
    CHECK(restored.serialize() == selector.serialize());
}

TEST_CASE("Paint thumbnail partitions preserve per-color geometry", "[TriangleSelector][PaintingSave]")
{
    TriangleMesh     mesh(painting_grid(12));
    TriangleSelector selector(mesh);
    const auto       high_state = static_cast<EnforcerBlockerType>(120);
    for (int i = 0; i < int(mesh.its.indices.size()); ++i)
        if (i % 3 != 0)
            selector.set_facet(i, i % 3 == 1 ? EnforcerBlockerType::Extruder1 : high_state);
    paint_grid_cell(selector, 12, 6, 6, EnforcerBlockerType::Extruder2);

    std::vector<indexed_triangle_set> partitions;
    selector.get_facets(partitions);
    REQUIRE(partitions.size() == 121);
    for (size_t state = 0; state < partitions.size(); ++state) {
        const auto expected = selector.get_facets(static_cast<EnforcerBlockerType>(state));
        CHECK(partitions[state].vertices == expected.vertices);
        CHECK(partitions[state].indices == expected.indices);
    }
    selector.reset();
    selector.get_facets(partitions);
    REQUIRE(partitions.size() == 1);
    CHECK(partitions.front().indices.size() == mesh.its.indices.size());
}

TEST_CASE("Benchmark painting save preparation", "[.benchmark][PaintingSave]")
{
    TriangleMesh     mesh(painting_grid(384));
    TriangleSelector selector(mesh);
    for (int i = 0; i < int(mesh.its.indices.size()); ++i)
        selector.set_facet(i, static_cast<EnforcerBlockerType>(i % 2 ? 120 : 1));

    const auto                        start = std::chrono::steady_clock::now();
    std::vector<indexed_triangle_set> previous;
    for (int state = 0; state <= 120; ++state)
        previous.push_back(selector.get_facets(static_cast<EnforcerBlockerType>(state)));
    const auto                        grouped_start = std::chrono::steady_clock::now();
    std::vector<indexed_triangle_set> grouped;
    selector.get_facets(grouped);
    const auto grouped_end = std::chrono::steady_clock::now();
    REQUIRE(previous.size() == grouped.size());
    for (size_t i = 0; i < grouped.size(); ++i) {
        REQUIRE(previous[i].vertices == grouped[i].vertices);
        REQUIRE(previous[i].indices == grouped[i].indices);
    }

    Model model;
    auto& annotation = model.add_object()->add_volume(TriangleMesh(painting_grid(1)))->mmu_segmentation_facets;
    TriangleSelector::TriangleSplittingData data;
    data.triangles_to_split.emplace_back(0, 0);
    data.bitstream.resize(4 * 262144);
    for (size_t i = 0; i < data.bitstream.size(); ++i)
        data.bitstream[i] = i % 3 == 0;
    annotation.set_data(std::move(data));
    const auto& bits         = annotation.get_data().bitstream;
    const auto  encode_start = std::chrono::steady_clock::now();
    std::string previous_encoding;
    for (size_t offset = 0; offset < bits.size(); offset += 4) {
        int code = 0;
        for (int bit = 3; bit >= 0; --bit)
            code = (code << 1) | int(bits[offset + bit]);
        previous_encoding.insert(previous_encoding.begin(), "0123456789ABCDEF"[code]);
    }
    const auto encode_new_start = std::chrono::steady_clock::now();
    const auto encoding         = annotation.get_triangle_as_string(0);
    const auto encode_end       = std::chrono::steady_clock::now();
    REQUIRE(encoding == previous_encoding);
    const auto ms = [](auto elapsed) { return std::chrono::duration<double, std::milli>(elapsed).count(); };
    std::cout << "Painting thumbnail mesh: previous=" << ms(grouped_start - start) << " ms optimized=" << ms(grouped_end - grouped_start)
              << " ms\n"
              << "Painting hex export: previous=" << ms(encode_new_start - encode_start)
              << " ms optimized=" << ms(encode_end - encode_new_start) << " ms\n";
}

TEST_CASE("Sparse brush updates cover all changed leaves on a dense mesh", "[TriangleSelector][PaintingUpdates]")
{
    constexpr int                   side = 192; // 73,728 triangles spanning several render chunks.
    TriangleMesh                    mesh(painting_grid(side));
    PaintingUpdateSelector          selector(mesh);
    std::vector<std::vector<float>> cached_geometry;
    for (int facet = 0; facet < int(mesh.its.indices.size()); ++facet)
        cached_geometry.push_back(selector.render_data(facet));

    const auto apply_and_check = [&](int x, int y, EnforcerBlockerType state) {
        selector.touched_facets.clear();
        paint_grid_cell(selector, side, x, y, state);
        REQUIRE_FALSE(selector.touched_facets.empty());
        CHECK(selector.touched_facets.size() < 32);
        for (int facet : selector.touched_facets)
            cached_geometry[facet] = selector.render_data(facet);
        for (int facet = 0; facet < int(mesh.its.indices.size()); ++facet) {
            if (cached_geometry[facet] != selector.render_data(facet)) {
                FAIL("Paint changed an original triangle without notifying its renderer: " << facet);
            }
        }
    };

    apply_and_check(10, 10, EnforcerBlockerType::Extruder1);
    apply_and_check(130, 100, EnforcerBlockerType::Extruder2);
    // Revisit a previously traversed area, including subdivision storage reuse.
    apply_and_check(10, 10, static_cast<EnforcerBlockerType>(33));
    selector.garbage_collect();
    for (int facet = 0; facet < int(mesh.its.indices.size()); ++facet)
        REQUIRE(cached_geometry[facet] == selector.render_data(facet));
    apply_and_check(10, 10, EnforcerBlockerType::NONE);
}

TEST_CASE("Brush traversal can revisit rejected and previously painted triangles", "[TriangleSelector][PaintingUpdates]")
{
    constexpr int          side = 8;
    TriangleMesh           mesh(painting_grid(side));
    PaintingUpdateSelector selector(mesh);
    paint_grid_cell(selector, side, 3, 3, EnforcerBlockerType::Extruder1, false);
    const int painted_count = selector.num_facets(EnforcerBlockerType::Extruder1);
    REQUIRE(painted_count > 0);

    selector.set_replace_filter({EnforcerBlockerType::Extruder2});
    paint_grid_cell(selector, side, 3, 3, EnforcerBlockerType::Extruder3, false);
    CHECK(selector.num_facets(EnforcerBlockerType::Extruder1) == painted_count);
    CHECK(selector.num_facets(EnforcerBlockerType::Extruder3) == 0);

    selector.clear_replace_filter();
    paint_grid_cell(selector, side, 3, 3, EnforcerBlockerType::Extruder2, false);
    CHECK(selector.num_facets(EnforcerBlockerType::Extruder1) == 0);
    CHECK(selector.num_facets(EnforcerBlockerType::Extruder2) == painted_count);
}

TEST_CASE("Fill contours survive selecting, clearing, and resetting", "[TriangleSelector][PaintingUpdates]")
{
    TriangleMesh     mesh(painting_grid(8));
    TriangleSelector selector(mesh);
    CHECK(selector.get_seed_fill_contour().empty());
    const Vec3f hit(0.25f, 0.25f, 0.f);

    selector.bucket_fill_select_triangles(hit, 0, TriangleSelector::ClippingPlane(), -1.f, false, true);
    const auto contour = selector.get_seed_fill_contour();
    REQUIRE_FALSE(contour.empty());
    selector.seed_fill_unselect_all_triangles();
    CHECK(selector.get_seed_fill_contour().empty());

    selector.seed_fill_select_triangles(hit, 0, Transform3d::Identity(), TriangleSelector::ClippingPlane(), 30.f);
    selector.seed_fill_apply_on_triangles(EnforcerBlockerType::Extruder2);
    CHECK(selector.num_facets(EnforcerBlockerType::Extruder2) == int(mesh.its.indices.size()));
    selector.reset();
    CHECK(selector.get_seed_fill_contour().empty());

    selector.bucket_fill_select_triangles(hit, 0, TriangleSelector::ClippingPlane(), -1.f, false, true);
    CHECK(selector.get_seed_fill_contour() == contour);
}

TEST_CASE("Cleared fill selection cannot reappear when a painted parent becomes a leaf", "[TriangleSelector][PaintingUpdates]")
{
    TriangleMesh     mesh(painting_grid(8));
    TriangleSelector selector(mesh);
    const Vec3f      hit(0.25f, 0.25f, 0.f);
    selector.bucket_fill_select_triangles(hit, 0, TriangleSelector::ClippingPlane(), -1.f, false, false);
    REQUIRE_FALSE(selector.get_seed_fill_contour().empty());

    paint_grid_cell(selector, 8, 0, 0, EnforcerBlockerType::Extruder2);
    selector.seed_fill_unselect_all_triangles();
    selector.set_facet(0, EnforcerBlockerType::Extruder1);
    selector.bucket_fill_select_triangles(hit, 0, TriangleSelector::ClippingPlane(), -1.f, false, false);
    CHECK_FALSE(selector.get_seed_fill_contour().empty());
}

TEST_CASE("Single triangle fill updates stay local after subdivision and compaction", "[TriangleSelector][PaintingUpdates]")
{
    constexpr int          side = 192;
    TriangleMesh           mesh(painting_grid(side));
    PaintingUpdateSelector selector(mesh);
    paint_grid_cell(selector, side, 10, 10, EnforcerBlockerType::Extruder1);
    selector.garbage_collect();
    selector.touched_facets.clear();

    const int facet = 2 * (10 * side + 10);
    selector.bucket_fill_select_triangles(Vec3f(10.25f, 10.25f, 0.f), facet, TriangleSelector::ClippingPlane(), -1.f, false, true);
    REQUIRE_FALSE(selector.get_seed_fill_contour().empty());
    selector.seed_fill_apply_on_triangles(EnforcerBlockerType::Extruder2);
    CHECK(selector.touched_facets == std::set<int>{facet});
    CHECK(selector.num_facets(EnforcerBlockerType::Extruder2) == 1);
    selector.garbage_collect();
    selector.seed_fill_unselect_all_triangles();
    CHECK(selector.get_seed_fill_contour().empty());

    selector.touched_facets.clear();
    selector.seed_fill_apply_on_triangles(EnforcerBlockerType::Extruder3);
    CHECK(selector.touched_facets.empty());
    CHECK_FALSE(selector.has_facets(EnforcerBlockerType::Extruder3));
}

TEST_CASE("Overhang painting uses the transformed normal", "[TriangleSelector][PaintingUpdates]")
{
    TriangleMesh mesh(painting_grid(4));
    Transform3d  transform = Transform3d::Identity();
    transform.linear() = Eigen::AngleAxisd(Geometry::deg2rad(150.), Vec3d::UnitX()).toRotationMatrix() * Vec3d(2., 1., 0.5).asDiagonal();

    const auto paint = [&](TriangleSelector& selector, float overhang_angle) {
        auto cursor = TriangleSelector::SinglePointCursor::cursor_factory(Vec3f(0.25f, 0.25f, 0.f), Vec3f(0.f, 0.f, 100.f), 100.f,
                                                                          TriangleSelector::SPHERE, transform,
                                                                          TriangleSelector::ClippingPlane());
        selector.select_patch(0, std::move(cursor), EnforcerBlockerType::ENFORCER, transform, false, overhang_angle);
    };
    TriangleSelector accepted(mesh);
    paint(accepted, 45.f);
    CHECK(accepted.num_facets(EnforcerBlockerType::ENFORCER) == int(mesh.its.indices.size()));
    TriangleSelector rejected(mesh);
    paint(rejected, 10.f);
    CHECK_FALSE(rejected.has_facets(EnforcerBlockerType::ENFORCER));
    paint(rejected, 0.f);
    CHECK(rejected.num_facets(EnforcerBlockerType::ENFORCER) == int(mesh.its.indices.size()));
}

TEST_CASE("Cached neighbors follow changes of the triangle tree", "[TriangleSelector][PaintingUpdates]")
{
    constexpr int          side = 40;
    TriangleMesh           mesh(painting_grid(side));
    PaintingUpdateSelector selector(mesh);
    REQUIRE(selector.cached_neighbors_match_fresh());

    for (int i = 0; i < 30; ++i) {
        INFO("Iteration " << i);
        // Subdivide.
        paint_grid_cell(selector, side, (i * 7) % side, (i * 11) % side, EnforcerBlockerType(1 + i % 3));
        REQUIRE(selector.cached_neighbors_match_fresh());
        // Paint a whole cell without splitting, which removes the children painted before.
        paint_grid_cell(selector, side, (i * 7) % side, (i * 11) % side, EnforcerBlockerType(1 + i % 3), false);
        REQUIRE(selector.cached_neighbors_match_fresh());
        if (i % 4 == 0) {
            const Vec3f hit(float((i * 7) % side) + 0.25f, float((i * 11) % side) + 0.25f, 0.f);
            selector.bucket_fill_select_triangles(hit, 2 * (((i * 11) % side) * side + (i * 7) % side), TriangleSelector::ClippingPlane(), -1.f, true, true);
            selector.seed_fill_apply_on_triangles(EnforcerBlockerType(4));
            selector.seed_fill_unselect_all_triangles();
            REQUIRE(selector.cached_neighbors_match_fresh());
        }
        if (i % 10 == 9) {
            selector.garbage_collect();
            REQUIRE(selector.cached_neighbors_match_fresh());
            const TriangleSelector::TriangleSplittingData data = selector.serialize();
            selector.deserialize(data);
            REQUIRE(selector.cached_neighbors_match_fresh());
        }
    }
}

TEST_CASE("Brush edge limit scales with the brush radius", "[TriangleSelector][PaintingUpdates]")
{
    constexpr int side = 8;
    TriangleMesh  mesh(painting_grid(side));
    const auto    leaves_after_stroke = [&](float radius) {
        PaintingUpdateSelector selector(mesh);
        auto cursor = TriangleSelector::SinglePointCursor::cursor_factory(Vec3f(4.1f, 4.2f, 0.f), Vec3f(0.f, 0.f, 100.f), radius,
                                                                         TriangleSelector::SPHERE, Transform3d::Identity(),
                                                                         TriangleSelector::ClippingPlane());
        selector.select_patch(2 * (4 * side + 4), std::move(cursor), EnforcerBlockerType::Extruder1, Transform3d::Identity(), true);
        return selector.leaf_count();
    };
    // Twice the radius doubles the boundary length but also doubles the allowed edge length, up to the 0.2 mm cap.
    const size_t small  = leaves_after_stroke(0.5f);
    const size_t medium = leaves_after_stroke(1.f);
    const size_t large  = leaves_after_stroke(2.f);
    CHECK(small > 128);
    CHECK(medium > 128);
    CHECK(large > 128);
    CHECK(medium < 2 * small);
    CHECK(large < 2 * medium);
}

TEST_CASE("Height range painting does not depend on the thread count", "[TriangleSelector][PaintingUpdates]")
{
    TriangleMesh mesh(its_make_sphere(10., PI / 60.));
    const auto paint = [&](bool full_depth) {
        TriangleSelector selector(mesh);
        auto cursor = TriangleSelector::SinglePointCursor::cursor_factory(2.f, Vec3f(0.f, -50.f, 2.f), 1.5f, Transform3d::Identity(),
                                                                         TriangleSelector::ClippingPlane(), full_depth);
        selector.select_patch(0, std::move(cursor), EnforcerBlockerType::Extruder2, Transform3d::Identity(), true);
        return selector.serialize();
    };
    for (bool full_depth : {false, true}) {
        DYNAMIC_SECTION("full depth " << full_depth) {
            TriangleSelector::TriangleSplittingData serial;
            {
                tbb::global_control single_thread(tbb::global_control::max_allowed_parallelism, 1);
                serial = paint(full_depth);
            }
            const TriangleSelector::TriangleSplittingData parallel = paint(full_depth);
            REQUIRE_FALSE(serial.triangles_to_split.empty());
            CHECK(serial.triangles_to_split == parallel.triangles_to_split);
            CHECK(serial.bitstream == parallel.bitstream);
        }
    }
}

TEST_CASE("Painting data survives the undo stack encoding", "[TriangleSelector][PaintingUpdates]")
{
    constexpr int          side = 60;
    TriangleMesh           mesh(painting_grid(side));
    PaintingUpdateSelector selector(mesh);
    for (int i = 0; i < 40; ++i)
        paint_grid_cell(selector, side, (i * 7) % side, (i * 13) % side, EnforcerBlockerType(1 + i % 5));
    const TriangleSelector::TriangleSplittingData data = selector.serialize();
    REQUIRE_FALSE(data.bitstream.empty());

    std::stringstream stream;
    {
        cereal::BinaryOutputArchive archive(stream);
        archive(data);
    }
    TriangleSelector::TriangleSplittingData loaded;
    {
        cereal::BinaryInputArchive archive(stream);
        archive(loaded);
    }
    CHECK(loaded == data);
    // Packed bits take an eighth of a byte each, plus the 8-byte mapping per split triangle.
    CHECK(stream.str().size() < data.bitstream.size() / 4 + 8 * data.triangles_to_split.size() + 256);
}

TEST_CASE("Parallel painting encoder matches the storage format", "[TriangleSelector][PaintingUpdates]")
{
    constexpr int          side = 100; // 20,000 original triangles, encoded as several ranges.
    const TriangleMesh     mesh(painting_grid(side));
    PaintingUpdateSelector selector(mesh);
    CHECK(selector.serialize() == selector.serialize_reference());

    std::mt19937     random(7);
    const std::array states{0, 1, 2, 3, 4, 17, 18, 32, 33, 47, 48, 254, 255};
    for (int i = 0; i < 400; ++i)
        paint_grid_cell(selector, side, 1 + random() % (side - 2), 1 + random() % (side - 2), EnforcerBlockerType(states[random() % states.size()]));
    for (int i = 0; i < 3000; ++i) {
        const int facet = random() % mesh.its.indices.size();
        selector.set_facet(facet, EnforcerBlockerType(states[random() % states.size()]));
    }
    // The very first and last triangles are the edges of the ranges.
    selector.set_facet(0, EnforcerBlockerType(255));
    selector.set_facet(int(mesh.its.indices.size()) - 1, EnforcerBlockerType(33));

    const TriangleSelector::TriangleSplittingData reference = selector.serialize_reference();
    for (const size_t threads : {size_t(1), size_t(3), size_t(tbb::global_control::active_value(tbb::global_control::max_allowed_parallelism))}) {
        tbb::global_control limit(tbb::global_control::max_allowed_parallelism, threads);
        CHECK(selector.serialize() == reference);
        CHECK(selector.cached_neighbors_match_fresh());
    }
}

TEST_CASE("Restoring painting in place matches loading it from scratch", "[TriangleSelector][PaintingUpdates]")
{
    constexpr int      side = 40;
    const TriangleMesh mesh(painting_grid(side));
    const int          num_facets = int(mesh.its.indices.size());
    const auto         render_all = [num_facets](const PaintingUpdateSelector& selector) {
        std::vector<std::vector<float>> data;
        for (int facet = 0; facet < num_facets; ++facet)
            data.emplace_back(selector.render_data(facet));
        return data;
    };

    for (unsigned int seed = 1; seed <= 6; ++seed) {
        CAPTURE(seed);
        std::mt19937           random(seed);
        PaintingUpdateSelector selector(mesh);
        // The first snapshot is the unpainted mesh.
        std::vector<TriangleSelector::TriangleSplittingData> snapshots{selector.serialize()};
        int num_in_place = 0;
        for (int step = 0; step < 120; ++step) {
            CAPTURE(step);
            const int  x     = 1 + random() % (side - 2);
            const int  y     = 1 + random() % (side - 2);
            const auto state = EnforcerBlockerType(random() % 20);
            const Vec3f hit(float(x) + 0.25f, float(y) + 0.25f, 0.f);
            switch (random() % 6) {
            case 0:
            case 1:
            case 2: paint_grid_cell(selector, side, x, y, state); break;
            case 3: // Adjacent split triangles share midpoints.
                paint_grid_cell(selector, side, x, y, state);
                paint_grid_cell(selector, side, x + 1 < side ? x + 1 : x - 1, y, EnforcerBlockerType(1 + random() % 5));
                break;
            case 4:
                selector.bucket_fill_select_triangles(hit, 2 * (y * side + x), TriangleSelector::ClippingPlane(), 30.f, false);
                selector.seed_fill_apply_on_triangles(state);
                break;
            case 5: selector.garbage_collect(); break;
            }
            snapshots.emplace_back(selector.serialize());
            REQUIRE(snapshots.back() == selector.serialize_reference());

            if (random() % 3 != 0)
                continue;
            // Undo a few steps or jump anywhere, sometimes with a fill still highlighted under the mouse.
            const size_t target = random() % 3 == 0 ? random() % snapshots.size() :
                                                      snapshots.size() - 1 - std::min<size_t>(snapshots.size() - 1, random() % 4);
            if (random() % 2 == 0)
                selector.bucket_fill_select_triangles(hit, 2 * (y * side + x), TriangleSelector::ClippingPlane(), 30.f, true);
            const auto before = render_all(selector);
            selector.touched_facets.clear();
            const bool in_place = selector.restore(snapshots[target]);
            num_in_place += in_place;

            PaintingUpdateSelector fresh(mesh);
            fresh.deserialize(snapshots[target], false);
            REQUIRE(selector.serialize() == snapshots[target]);
            REQUIRE(selector.leaf_count() == fresh.leaf_count());
            const auto after = render_all(selector);
            REQUIRE(after == render_all(fresh));
            REQUIRE(selector.cached_neighbors_match_fresh());
            if (in_place)
                for (int facet = 0; facet < num_facets; ++facet)
                    REQUIRE((before[facet] == after[facet] || selector.touched_facets.count(facet) == 1));
        }
        CHECK(num_in_place > 5);

        // Back to the unpainted mesh, and once more with nothing left to do.
        selector.restore(snapshots.front());
        CHECK(selector.serialize() == snapshots.front());
        CHECK(selector.leaf_count() == size_t(num_facets));
        selector.touched_facets.clear();
        CHECK(selector.restore(snapshots.front()));
        CHECK(selector.touched_facets.empty());
    }
}

TEST_CASE("Undoing one stroke updates only the triangles it changed", "[TriangleSelector][PaintingUpdates]")
{
    constexpr int          side = 60;
    const TriangleMesh     mesh(painting_grid(side));
    PaintingUpdateSelector selector(mesh);
    paint_grid_cell(selector, side, 10, 10, EnforcerBlockerType::Extruder2);
    const auto before = selector.serialize();
    selector.touched_facets.clear();
    paint_grid_cell(selector, side, 40, 40, EnforcerBlockerType::Extruder3);
    const std::set<int> stroke = selector.touched_facets;
    REQUIRE_FALSE(stroke.empty());

    selector.touched_facets.clear();
    REQUIRE(selector.restore(before));
    CHECK(selector.serialize() == before);
    CHECK_FALSE(selector.touched_facets.empty());
    CHECK(std::includes(stroke.begin(), stroke.end(), selector.touched_facets.begin(), selector.touched_facets.end()));

#ifdef NDEBUG
    // States above the limit are dropped, as deserialize() does. It asserts on them in debug builds.
    selector.set_facet(5, EnforcerBlockerType(40));
    const auto with_high_state = selector.serialize();
    PaintingUpdateSelector fresh(mesh);
    fresh.deserialize(with_high_state, false, EnforcerBlockerType(16));
    CHECK(selector.restore(with_high_state, EnforcerBlockerType(16)));
    CHECK(selector.serialize() == fresh.serialize());
    // The dropped state is not seen as a difference again.
    selector.touched_facets.clear();
    CHECK(selector.restore(with_high_state, EnforcerBlockerType(16)));
    CHECK(selector.touched_facets.empty());
#endif
}

TEST_CASE("Imported project circle brush CPU benchmark", "[.][TriangleSelector][PaintingFileBenchmark]")
{
    const char* path = std::getenv("SLIC3R_PAINT_BENCHMARK_FILE");
    if (path == nullptr)
        SKIP("Set SLIC3R_PAINT_BENCHMARK_FILE to a local 3MF project");
    const std::string previous_temporary_dir = temporary_dir();
    if (const char* temp = std::getenv("TEMP"))
        set_temporary_dir(temp);
    struct RestoreTemporaryDirectory
    {
        std::string path;
        ~RestoreTemporaryDirectory() { set_temporary_dir(path); }
    } restore_temporary_dir{previous_temporary_dir};
    using Clock       = std::chrono::steady_clock;
    const auto start  = Clock::now();
    Model      model  = Model::read_from_file(path, nullptr, nullptr, LoadStrategy::LoadModel | LoadStrategy::Silence);
    const auto loaded = Clock::now();
    REQUIRE_FALSE(model.objects.empty());
    size_t original_triangles = 0;
    size_t leaf_triangles     = 0;
    size_t paint_characters   = 0;
    double deserialize_ms     = 0.;
    double brush_ms           = 0.;
    double serialize_ms       = 0.;
    double paint_export_ms    = 0.;
    size_t brush_samples      = 0;
    for (const ModelObject* object : model.objects) {
        for (ModelVolume* volume : object->volumes) {
            if (!volume->is_model_part())
                continue;
            const TriangleMesh& mesh = volume->mesh();
            // Optional baseline dump: one original, unmodified hexadecimal paint record per facet.
            // This bypasses import compaction only in this opt-in benchmark, never in the application.
            if (const char* raw_path = std::getenv("SLIC3R_PAINT_RAW_RECORDS")) {
                std::ifstream raw(raw_path);
                REQUIRE(raw.good());
                TriangleSelector::TriangleSplittingData original;
                std::string                             record;
                int                                     facet_idx = 0;
                bool                                    valid     = true;
                while (std::getline(raw, record)) {
                    if (!record.empty()) {
                        original.triangles_to_split.emplace_back(facet_idx, int(original.bitstream.size()));
                        for (auto digit = record.crbegin(); digit != record.crend(); ++digit) {
                            const int code = *digit <= '9' ? *digit - '0' : *digit - 'A' + 10;
                            valid          = valid && code >= 0 && code < 16;
                            if (!valid)
                                break;
                            for (int bit = 0; bit < 4; ++bit)
                                original.bitstream.push_back((code >> bit) & 1);
                        }
                    }
                    ++facet_idx;
                }
                REQUIRE(valid);
                REQUIRE(size_t(facet_idx) == mesh.its.indices.size());
                if (!original.bitstream.empty())
                    original.update_used_states(0);
                volume->mmu_segmentation_facets.set_data(std::move(original));
            }
            original_triangles += mesh.its.indices.size();
            PaintingUpdateSelector selector(mesh);
            auto                   stage = Clock::now();
            selector.deserialize(volume->mmu_segmentation_facets.get_data(), false);
            deserialize_ms += std::chrono::duration<double, std::milli>(Clock::now() - stage).count();
            leaf_triangles += selector.leaf_count();
            // Exercise actual imported surface facets, including their existing color boundaries.
            stage = Clock::now();
            for (size_t sample = 0; sample < 32; ++sample) {
                const size_t facet_idx = sample * mesh.its.indices.size() / 32;
                const auto&  facet     = mesh.its.indices[facet_idx];
                const Vec3f  a         = mesh.its.vertices[facet[0]];
                const Vec3f  b         = mesh.its.vertices[facet[1]];
                const Vec3f  c         = mesh.its.vertices[facet[2]];
                const Vec3f  normal    = (b - a).cross(c - a);
                if (normal.squaredNorm() == 0.f)
                    continue;
                const Vec3f hit    = (a + b + c) / 3.f;
                const Vec3f camera = hit + normal.normalized() * 100.f;
                auto        cursor = TriangleSelector::DoublePointCursor::cursor_factory(hit, hit + (b - a) * 0.1f, camera, 0.5f,
                                                                                         TriangleSelector::CIRCLE, Transform3d::Identity(),
                                                                                         TriangleSelector::ClippingPlane());
                selector.select_patch(int(facet_idx), std::move(cursor), EnforcerBlockerType::Extruder3, Transform3d::Identity(), true);
                ++brush_samples;
            }
            brush_ms += std::chrono::duration<double, std::milli>(Clock::now() - stage).count();
            stage            = Clock::now();
            const auto saved = selector.serialize();
            serialize_ms += std::chrono::duration<double, std::milli>(Clock::now() - stage).count();
            stage = Clock::now();
            for (size_t facet = 0; facet < mesh.its.indices.size(); ++facet)
                paint_characters += volume->mmu_segmentation_facets.get_triangle_as_string(int(facet)).size();
            paint_export_ms += std::chrono::duration<double, std::milli>(Clock::now() - stage).count();
            CHECK_FALSE(saved.bitstream.empty());
        }
    }
    REQUIRE(brush_samples > 0);
    std::cout << "Imported project circle brush CPU benchmark (excludes raycast, OpenGL and ZIP compression):\n"
              << "  Load project: " << std::chrono::duration<double, std::milli>(loaded - start).count() << " ms\n"
              << "  Original triangles: " << original_triangles << ", painted leaves: " << leaf_triangles << "\n"
              << "  Construct painted selectors: " << deserialize_ms << " ms\n"
              << "  Circle brush average (r=0.5, " << brush_samples << " samples): " << brush_ms / brush_samples << " ms\n"
              << "  Serialize selectors after painting: " << serialize_ms << " ms\n"
              << "  Export imported paint records: " << paint_export_ms << " ms, " << paint_characters << " characters\n";
}

TEST_CASE("Dense mesh painting CPU benchmark", "[.][TriangleSelector][PaintingBenchmark]")
{
    constexpr int          side = 700;
    TriangleMesh           mesh(painting_grid(side)); // 980,000 original triangles.
    PaintingUpdateSelector exact_storage(mesh);
    exact_storage.discard_subdivision_headroom();
    PaintingUpdateSelector selector(mesh);
    using Clock        = std::chrono::steady_clock;
    const auto time_ms = [](const auto& operation) {
        const auto start = Clock::now();
        operation();
        return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    };

    const double exact_first_ms    = time_ms([&] { paint_grid_cell(exact_storage, side, 10, 10, EnforcerBlockerType::Extruder1); });
    const double reserved_first_ms = time_ms([&] { paint_grid_cell(selector, side, 10, 10, EnforcerBlockerType::Extruder1); });
    CHECK(exact_storage.render_data(2 * (10 * side + 10)) == selector.render_data(2 * (10 * side + 10)));

    constexpr int iterations = 200;
    const double  brush_ms   = time_ms([&] {
        for (int i = 0; i < iterations; ++i)
            paint_grid_cell(selector, side, 100 + i % 20, 100 + i / 20, EnforcerBlockerType::Extruder2, false);
    });
    const double  pointer_ms = time_ms([&] {
        for (int i = 0; i < iterations; ++i) {
            selector.bucket_fill_select_triangles(Vec3f(0.25f, 0.25f, 0.f), 0, TriangleSelector::ClippingPlane(), -1.f, false, true);
            selector.seed_fill_apply_on_triangles(EnforcerBlockerType::Extruder3);
            REQUIRE_FALSE(selector.get_seed_fill_contour().empty());
            selector.seed_fill_unselect_all_triangles();
        }
    });
    std::cout << "980000-triangle CPU benchmark (excludes raycast and OpenGL):\n"
              << "  First subdividing stroke, exact storage: " << exact_first_ms << " ms\n"
              << "  First subdividing stroke, reserved storage: " << reserved_first_ms << " ms\n"
              << "  Local brush average: " << brush_ms / iterations << " ms\n"
              << "  Single-triangle fill/apply/contour/clear average: " << pointer_ms / iterations << " ms\n";
    CHECK(selector.num_facets(EnforcerBlockerType::Extruder3) == 1);
}

TEST_CASE("Dense mesh painting tool benchmark", "[.][TriangleSelector][PaintingBenchmark]")
{
    constexpr int side = 700;
    TriangleMesh  mesh(painting_grid(side)); // 980,000 original triangles.
    using Clock        = std::chrono::steady_clock;
    const auto time_ms = [](const auto& operation) {
        const auto start = Clock::now();
        operation();
        return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    };
    const Vec3f camera(0.f, 0.f, 100.f);

    // A large brush dragged across the mesh, sampled every 0.25 mm like a mouse drag.
    PaintingUpdateSelector selector(mesh);
    const double large_brush_ms = time_ms([&] {
        for (int i = 0; i < 400; ++i) {
            const Vec3f a(50.f + 0.25f * i, 50.25f, 0.f);
            const Vec3f b(50.25f + 0.25f * i, 50.25f, 0.f);
            const int   facet = 2 * (50 * side + int(a.x()));
            auto cursor = TriangleSelector::DoublePointCursor::cursor_factory(a, b, camera, 4.f, TriangleSelector::SPHERE,
                                                                             Transform3d::Identity(), TriangleSelector::ClippingPlane());
            selector.select_patch(facet, std::move(cursor), EnforcerBlockerType::Extruder2, Transform3d::Identity(), true);
        }
    });
    const size_t leaves = selector.leaf_count();
    TriangleSelector::TriangleSplittingData serialized;
    const double serialize_ms = time_ms([&] { serialized = selector.serialize(); });
    size_t       undo_bytes   = 0;
    const double undo_ms      = time_ms([&] {
        std::stringstream stream;
        cereal::BinaryOutputArchive archive(stream);
        archive(serialized);
        undo_bytes = stream.str().size();
    });

    // Magic fill on the subdivided mesh: one hover and a simulated 50-sample drag.
    const Vec3f  fill_hit(300.25f, 300.25f, 0.f);
    const int    fill_facet = 2 * (300 * side + 300);
    const double magic_hover_ms = time_ms([&] {
        selector.bucket_fill_select_triangles(fill_hit, fill_facet, TriangleSelector::ClippingPlane(), -1.f, true, true);
    });
    selector.seed_fill_unselect_all_triangles();
    const double magic_drag_ms = time_ms([&] {
        // Mirrors the gizmo: an unchanged selection is applied once, and a sample inside the region that was just
        // painted skips the region search.
        uint64_t applied = std::numeric_limits<uint64_t>::max();
        for (int i = 0; i < 50; ++i) {
            if (applied != selector.seed_fill_revision()) {
                selector.seed_fill_apply_on_triangles(EnforcerBlockerType::Extruder3);
                applied = selector.seed_fill_revision();
            }
            if (!selector.is_selected_by_seed_fill(fill_hit, fill_facet))
                selector.bucket_fill_select_triangles(fill_hit, fill_facet, TriangleSelector::ClippingPlane(), -1.f, true, true);
        }
    });
    selector.seed_fill_unselect_all_triangles();

    // Full-depth height band covering the whole flat mesh.
    PaintingUpdateSelector height_selector(mesh);
    const double height_range_ms = time_ms([&] {
        auto cursor = TriangleSelector::SinglePointCursor::cursor_factory(-0.5f, camera, 1.f, Transform3d::Identity(),
                                                                         TriangleSelector::ClippingPlane(), true);
        height_selector.select_patch(0, std::move(cursor), EnforcerBlockerType::Extruder4, Transform3d::Identity(), true);
    });

    std::cout << "980000-triangle tool benchmark (excludes raycast and OpenGL):" << std::endl
              << "  Large brush (r=4) 400-sample stroke: " << large_brush_ms << " ms, leaf triangles: " << leaves << std::endl
              << "  Magic fill hover on subdivided mesh: " << magic_hover_ms << " ms" << std::endl
              << "  Magic fill 50-sample drag: " << magic_drag_ms << " ms" << std::endl
              << "  Full-depth height range stroke: " << height_range_ms << " ms" << std::endl
              << "  Serialize after the large brush stroke: " << serialize_ms << " ms" << std::endl
              << "  Undo stack encoding of it: " << undo_ms << " ms, " << undo_bytes << " bytes" << std::endl;
    CHECK(height_selector.num_facets(EnforcerBlockerType::Extruder4) == int(mesh.its.indices.size()));
}

TEST_CASE("Dense mesh stroke end and undo benchmark", "[.][TriangleSelector][PaintingBenchmark]")
{
    constexpr int side = 700;
    Model         model;
    ModelVolume*  volume = model.add_object()->add_volume(TriangleMesh(painting_grid(side))); // 980,000 original triangles.
    const TriangleMesh& mesh = volume->mesh();
    const Vec3f         camera(0.f, 0.f, 100.f);
    using Clock = std::chrono::steady_clock;
    // Adding a mesh to a model centers it.
    const Vec3f         origin = mesh.bounding_box().min.cast<float>();
    // Median of several runs, as a single run is easily disturbed.
    const auto median_ms = [](int runs, const auto& operation) {
        std::vector<double> times;
        for (int run = 0; run < runs; ++run) {
            const auto start = Clock::now();
            operation(run);
            times.push_back(std::chrono::duration<double, std::milli>(Clock::now() - start).count());
        }
        std::sort(times.begin(), times.end());
        return times[times.size() / 2];
    };
    const auto paint_line = [&](TriangleSelector& selector, float y, EnforcerBlockerType state) {
        for (float x = 20.f; x < 680.f; x += 2.f) {
            auto cursor = TriangleSelector::DoublePointCursor::cursor_factory(origin + Vec3f(x, y, 0.f), origin + Vec3f(x + 2.f, y, 0.f), camera, 1.3f,
                                                                             TriangleSelector::SPHERE, Transform3d::Identity(),
                                                                             TriangleSelector::ClippingPlane());
            selector.select_patch(2 * (int(y) * side + int(x)), std::move(cursor), state, Transform3d::Identity(), true);
        }
    };

    // A model that has been painted for a while: every original triangle colored, with 60 subdivided lines on top.
    PaintingUpdateSelector selector(mesh);
    for (int facet = 0; facet < int(mesh.its.indices.size()); ++facet)
        selector.set_facet(facet, EnforcerBlockerType(1 + facet / 50000 % 5));
    for (int line = 0; line < 60; ++line)
        paint_line(selector, 20.4f + 11.f * line, EnforcerBlockerType(2 + line % 4));
    // Guard against measuring a mesh that the brush missed.
    REQUIRE(selector.leaf_count() > mesh.its.indices.size() + 100000);
    volume->mmu_segmentation_facets.set(selector);
    const TriangleSelector::TriangleSplittingData before = volume->mmu_segmentation_facets.get_data();

    TriangleSelector::TriangleSplittingData serialized;
    const double serialize_ms = median_ms(9, [&](int) { serialized = selector.serialize(); });
    const double set_ms       = median_ms(9, [&](int run) {
        selector.set_facet(0, EnforcerBlockerType(1 + run % 2));
        volume->mmu_segmentation_facets.set(selector);
    });
    std::string encoded;
    const double encode_ms = median_ms(9, [&](int) {
        std::ostringstream stream;
        cereal::BinaryOutputArchive archive(stream);
        archive(before);
        encoded = stream.str();
    });
    TriangleSelector::TriangleSplittingData decoded;
    const double decode_ms = median_ms(9, [&](int) {
        std::istringstream stream(encoded);
        cereal::BinaryInputArchive archive(stream);
        archive(decoded);
    });
    CHECK(decoded == before);
    std::unique_ptr<PaintingUpdateSelector> rebuilt;
    const double construct_ms   = median_ms(5, [&](int) { rebuilt = std::make_unique<PaintingUpdateSelector>(mesh); });
    const double deserialize_ms = median_ms(5, [&](int) { rebuilt->deserialize(before, true); });
    CHECK(rebuilt->serialize() == before);

    // Undo and redo of one more stroke, replacing only what it changed.
    selector.restore(before);
    paint_line(selector, 345.4f, EnforcerBlockerType(7)); // A color that is not used yet.
    const TriangleSelector::TriangleSplittingData after = selector.serialize();
    REQUIRE(after != before);
    bool         in_place   = true;
    const double restore_ms = median_ms(9, [&](int run) { in_place &= selector.restore(run % 2 == 0 ? before : after); });
    CHECK(in_place);
    CHECK(selector.serialize() == before);

    std::cout << "980000-triangle stroke end and undo benchmark, " << selector.leaf_count() << " leaves, " << encoded.size()
              << " undo bytes (medians, excludes OpenGL and the scene):\n"
              << "  Stroke end, serialize painting: " << serialize_ms << " ms\n"
              << "  Stroke end, store in the model: " << set_ms << " ms\n"
              << "  Undo stack encode: " << encode_ms << " ms\n"
              << "  Undo stack decode: " << decode_ms << " ms\n"
              << "  Undo, construct selector: " << construct_ms << " ms\n"
              << "  Undo, deserialize painting: " << deserialize_ms << " ms\n"
              << "  Undo, restore one stroke in place: " << restore_ms << " ms" << std::endl;
}
