#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "libslic3r/GCode/WipeTower2.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Polyline.hpp"
#include "libslic3r/Geometry/ConvexHull.hpp"

#include <cmath>
#include <cstdlib>
#include <sstream>
#include <vector>

using namespace Slic3r;

namespace {

// Config for the pure extract_wipe_volumes parsing.
FullPrintConfig make_config(bool semm = true,
                            bool purge_in_prime_tower = true,
                            std::vector<double> flush_matrix = { 0, 50, 50, 0 },
                            double flush_multiplier = 1.0,
                            std::vector<double> min_purge = { 0, 0 })
{
    FullPrintConfig c = FullPrintConfig::defaults();
    c.single_extruder_multi_material.value = semm;
    c.purge_in_prime_tower.value           = purge_in_prime_tower;
    c.flush_volumes_matrix.values          = std::move(flush_matrix);
    c.flush_multiplier.value               = flush_multiplier;
    c.filament_minimal_purge_on_wipe_tower.values = std::move(min_purge);
    return c;
}

// Full config for constructing a 2-extruder WipeTower2.
FullPrintConfig make_full_config(const std::string &printer_model = "Generic")
{
    FullPrintConfig c = FullPrintConfig::defaults();
    c.single_extruder_multi_material.value = true;
    c.purge_in_prime_tower.value           = true;
    c.flush_volumes_matrix.values          = { 0, 50, 50, 0 };
    c.flush_multiplier.value               = 1.0;
    c.filament_minimal_purge_on_wipe_tower.values = { 0, 0 };
    c.filament_adhesiveness_category.values = { 0, 0 };
    c.printable_area.values = { Vec2d(0, 0), Vec2d(250, 0), Vec2d(250, 250), Vec2d(0, 250) };
    c.gcode_flavor.value    = gcfKlipper; // isolate the U1 branch from the Marlin flavor branch
    c.printer_model.value   = printer_model;
    return c;
}

// Construct a 2-extruder WipeTower2 with the production-required setup.
WipeTower2 make_tower(const FullPrintConfig &config)
{
    WipeTower2 wt(config, config, 0, Vec3d::Zero(), { { 0.f, 50.f }, { 50.f, 0.f } }, 0);
    wt.set_extruder(0, config);
    wt.set_extruder(1, config);
    wt.set_filament_categories({ 0, 0 }); // production calls this before generate_new (Print.cpp:3461)
    return wt;
}

// Does any generated tool-change gcode contain the given substring?
bool any_gcode_contains(const std::vector<std::vector<WipeTower::ToolChangeResult>> &result, const char *needle)
{
    for (const auto &layer : result)
        for (const auto &tcr : layer)
            if (tcr.gcode.find(needle) != std::string::npos)
                return true;
    return false;
}

// Does a single layer's generated gcode contain the given substring?
bool layer_gcode_contains(const std::vector<WipeTower::ToolChangeResult> &layer, const char *needle)
{
    for (const auto &tcr : layer)
        if (tcr.gcode.find(needle) != std::string::npos)
            return true;
    return false;
}

// Depth (y-extent in mm) of a tower cross-section, from its wall+brim polylines.
// The wipe tower is a stack of blocks along y, so the depth at a layer is the
// y-extent of the generated outer wall at that z.
double tower_depth_mm(const Polylines &polylines)
{
    BoundingBox box = get_extents(polylines);
    return unscale<double>(box.max.y() - box.min.y());
}

} // namespace

// ---------------------------------------------------------------------------
// extract_wipe_volumes (pure parsing)
// ---------------------------------------------------------------------------

SCENARIO("WipeTower2 extract_wipe_volumes parses the flush matrix", "[WipeTower2]") {
    GIVEN("a 2x2 flush matrix with SEMM and purge enabled") {
        FullPrintConfig config = make_config(true, true, { 10, 20, 30, 40 }, 1.0, { 0, 0 });
        WHEN("extracted") {
            auto vols = WipeTower2::extract_wipe_volumes(config);
            THEN("the matrix is returned unchanged") {
                REQUIRE(vols.size() == 2);
                REQUIRE(vols[0] == std::vector<float>{ 10.f, 20.f });
                REQUIRE(vols[1] == std::vector<float>{ 30.f, 40.f });
            }
        }
    }
}

SCENARIO("WipeTower2 extract_wipe_volumes is zeroed when purge or SEMM is disabled", "[WipeTower2]") {
    GIVEN("SEMM disabled") {
        FullPrintConfig config = make_config(false, true, { 10, 20, 30, 40 }, 1.0, { 0, 0 });
        THEN("the matrix is all zeros") {
            auto vols = WipeTower2::extract_wipe_volumes(config);
            REQUIRE(vols[0] == std::vector<float>{ 0.f, 0.f });
            REQUIRE(vols[1] == std::vector<float>{ 0.f, 0.f });
        }
    }
    GIVEN("purge_in_prime_tower disabled") {
        FullPrintConfig config = make_config(true, false, { 10, 20, 30, 40 }, 1.0, { 0, 0 });
        THEN("the matrix is all zeros") {
            auto vols = WipeTower2::extract_wipe_volumes(config);
            REQUIRE(vols[0] == std::vector<float>{ 0.f, 0.f });
            REQUIRE(vols[1] == std::vector<float>{ 0.f, 0.f });
        }
    }
}

SCENARIO("WipeTower2 extract_wipe_volumes applies the multiplier and the minimal-purge floor", "[WipeTower2]") {
    GIVEN("a multiplier of 2") {
        FullPrintConfig config = make_config(true, true, { 10, 20, 30, 40 }, 2.0, { 0, 0 });
        THEN("the volumes are scaled") {
            auto vols = WipeTower2::extract_wipe_volumes(config);
            REQUIRE(vols[0] == std::vector<float>{ 20.f, 40.f });
            REQUIRE(vols[1] == std::vector<float>{ 60.f, 80.f });
        }
    }
    GIVEN("a minimal-purge floor above some entries") {
        FullPrintConfig config = make_config(true, true, { 10, 20, 30, 40 }, 1.0, { 15, 35 });
        THEN("entries are raised to the floor") {
            auto vols = WipeTower2::extract_wipe_volumes(config);
            REQUIRE(vols[0] == std::vector<float>{ 15.f, 35.f }); // max(10,15), max(20,35)
            REQUIRE(vols[1] == std::vector<float>{ 30.f, 40.f }); // max(30,15), max(40,35)
        }
    }
}

// ---------------------------------------------------------------------------
// get_wipe_tower_cone_base (pure math)
// ---------------------------------------------------------------------------

SCENARIO("WipeTower2 get_wipe_tower_cone_base", "[WipeTower2]") {
    GIVEN("a zero cone angle") {
        THEN("the cone base radius is zero and support scale is one") {
            auto [R, support_scale] = WipeTower2::get_wipe_tower_cone_base(60.0, 10.0, 10.0, 0.0);
            REQUIRE_THAT(R, WithinRel(0.0, 1e-9));
            REQUIRE(support_scale == 1.0);
        }
    }
    GIVEN("a 90° cone angle with a small height") {
        THEN("the cone base radius is tan(45°)*height") {
            auto [R, support_scale] = WipeTower2::get_wipe_tower_cone_base(60.0, 10.0, 10.0, 90.0);
            REQUIRE_THAT(R, WithinRel(10.0, 1e-6)); // tan(45°)*10 = 10
            REQUIRE(support_scale == 1.0);          // R < diag, no scaling
        }
    }
}

// ---------------------------------------------------------------------------
// plan -> generate flow
// ---------------------------------------------------------------------------

SCENARIO("WipeTower2 plan→generate accounts depth monotonically", "[WipeTower2]") {
    GIVEN("toolchanges on several layers") {
        FullPrintConfig config = make_full_config();
        WipeTower2 wt = make_tower(config);

        wt.plan_toolchange(0.2f, 0.2f, 0, 1, 10.f);
        wt.plan_toolchange(0.4f, 0.2f, 1, 0, 10.f);
        wt.plan_toolchange(0.6f, 0.2f, 0, 1, 10.f);

        WHEN("generated") {
            std::vector<std::vector<WipeTower::ToolChangeResult>> result, local_z_result;
            wt.generate_new(result, local_z_result);

            THEN("the tower has positive depth") {
                REQUIRE(wt.get_depth() > 0.f);
            }
            THEN("the generated wall depth (y-extent) is monotonically non-increasing") {
                // get_z_and_depth_pairs() filters m_plan to strictly-decreasing depths,
                // so asserting over it is tautological. Instead assert the actual
                // generated per-layer geometry from get_outer_wall(): the tower's
                // depth at each layer is the y-extent of its wall polylines.
                const auto &wall = wt.get_outer_wall();
                REQUIRE(wall.size() >= 2);

                std::vector<double> depths;
                depths.reserve(wall.size());
                for (const auto &entry : wall)
                    depths.push_back(tower_depth_mm(entry.second));

                for (size_t i = 1; i < depths.size(); ++i)
                    REQUIRE(depths[i] <= depths[i - 1] + 1e-6);
            }
        }
    }
}

SCENARIO("WipeTower2 tool_change gcode contains a T command within the tower bbox", "[WipeTower2]") {
    GIVEN("a toolchange on a single layer") {
        FullPrintConfig config = make_full_config();
        WipeTower2 wt = make_tower(config);
        wt.plan_toolchange(0.2f, 0.2f, 0, 1, 10.f);

        WHEN("generated") {
            std::vector<std::vector<WipeTower::ToolChangeResult>> result, local_z_result;
            wt.generate_new(result, local_z_result);

            THEN("a tool change from tool 0 to tool 1 is emitted") {
                // The raw wipe-tower gcode carries the tool change as the
                // [change_filament_gcode] placeholder (substituted with "T<n>"
                // later), so verify the structured fields instead of grepping "T".
                bool found = false;
                for (const auto &layer : result)
                    for (const auto &tcr : layer)
                        if (tcr.is_tool_change) {
                            found = true;
                            REQUIRE(tcr.initial_tool == 0);
                            REQUIRE(tcr.new_tool == 1);
                        }
                REQUIRE(found);
            }
            THEN("the tool-change positions stay within the tower bbox (local coords)") {
                // start_pos/end_pos are in the tower's local coordinates, before the
                // global wipe-tower position is applied later.
                const float w = wt.width();
                const float d = wt.get_depth();
                for (const auto &layer : result)
                    for (const auto &tcr : layer) {
                        // start_pos is the local cleaning-box corner (inset by the
                        // perimeter width), so it is always inside the bbox. end_pos
                        // may be a retract/travel position outside the tower, so it
                        // is intentionally not bounded here.
                        REQUIRE(tcr.start_pos.x() >= -1e-3f);
                        REQUIRE(tcr.start_pos.y() >= -1e-3f);
                        REQUIRE(tcr.start_pos.x() <= w + 1e-3f);
                        REQUIRE(tcr.start_pos.y() <= d + 1e-3f);
                    }
            }
        }
    }
}

SCENARIO("WipeTower2 emits the U1 speed-override backup only for Snapmaker U1", "[WipeTower2]") {
    GIVEN("a Snapmaker U1 printer on a Klipper flavor") {
        FullPrintConfig config = make_full_config("Snapmaker U1");
        WipeTower2 wt = make_tower(config);
        wt.plan_toolchange(0.2f, 0.2f, 0, 1, 10.f);

        WHEN("generated") {
            std::vector<std::vector<WipeTower::ToolChangeResult>> result, local_z_result;
            wt.generate_new(result, local_z_result);
            THEN("the gcode contains the U1-only M220 B backup") {
                REQUIRE(any_gcode_contains(result, "M220 B"));
            }
        }
    }
    GIVEN("a non-U1 printer on the same flavor") {
        FullPrintConfig config = make_full_config("Generic");
        WipeTower2 wt = make_tower(config);
        wt.plan_toolchange(0.2f, 0.2f, 0, 1, 10.f);

        WHEN("generated") {
            std::vector<std::vector<WipeTower::ToolChangeResult>> result, local_z_result;
            wt.generate_new(result, local_z_result);
            THEN("the gcode does not contain M220 B") {
                REQUIRE_FALSE(any_gcode_contains(result, "M220 B"));
            }
        }
    }
}

SCENARIO("WipeTower2 chamfer controls the non-first-layer brim", "[WipeTower2]") {
    // The chamfer only changes the brim on non-first layers, which is observable
    // via get_outer_wall() (the per-layer wall+brim polylines), not get_brim_width().
    auto generate_wall = [](bool chamfer, float wipe0, float wipe1) {
        FullPrintConfig config = make_full_config();
        config.prime_tower_brim_width.value             = 5.0;
        config.prime_tower_brim_chamfer.value           = chamfer;
        config.prime_tower_brim_chamfer_max_width.value = 4.0;
        WipeTower2 wt = make_tower(config);
        wt.plan_toolchange(0.2f, 0.2f, 0, 1, wipe0);
        wt.plan_toolchange(0.4f, 0.2f, 1, 0, wipe1);
        std::vector<std::vector<WipeTower::ToolChangeResult>> result, local_z_result;
        wt.generate_new(result, local_z_result);
        return wt.get_outer_wall();
    };

    GIVEN("chamfer disabled") {
        std::map<float, Polylines> wall = generate_wall(false, 10.f, 10.f);
        THEN("the second layer has fewer polylines than the first (no brim)") {
            REQUIRE(wall.count(0.2f) == 1);
            REQUIRE(wall.count(0.4f) == 1);
            REQUIRE(wall.at(0.4f).size() < wall.at(0.2f).size());
        }
    }
    GIVEN("chamfer enabled with an equal wipe volume") {
        // Equal wipe volume (10 == 10) keeps required_depth equal across layers,
        // so depth_changed is false and the chamfer reduction actually prints.
        std::map<float, Polylines> wall = generate_wall(true, 10.f, 10.f);
        THEN("the second layer also carries a brim") {
            REQUIRE(wall.count(0.4f) == 1);
            REQUIRE(wall.at(0.4f).size() > 1);
        }
    }
    GIVEN("chamfer enabled but the tower depth changes") {
        // A larger first-layer wipe volume makes the tower taper: depth_changed is
        // true, so the non-first-layer brim is suppressed ("Stop print chamfer if
        // depth changes", WipeTower2.cpp).
        std::map<float, Polylines> wall = generate_wall(true, 40.f, 10.f);
        THEN("the second layer has no brim (wall only)") {
            REQUIRE(wall.count(0.4f) == 1);
            REQUIRE(wall.at(0.4f).size() == 1);
        }
    }
}

SCENARIO("WipeTower2 solid foundation", "[WipeTower2]") {
    struct Generated {
        std::vector<std::vector<WipeTower::ToolChangeResult>> result;
        std::map<float, Polylines>                            wall;
        float                                                 brim_width;
    };
    auto generate = [](bool foundation, int layers, float expansion) {
        FullPrintConfig config = make_full_config();
        config.prime_tower_brim_width.value           = 3.0;
        config.prime_tower_solid_foundation.value     = foundation;
        config.prime_tower_foundation_layers.value    = layers;
        config.prime_tower_foundation_expansion.value = expansion;
        WipeTower2 wt = make_tower(config);
        wt.plan_toolchange(0.2f, 0.2f, 0, 1, 10.f);
        wt.plan_toolchange(0.4f, 0.2f, 1, 0, 10.f);
        wt.plan_toolchange(0.6f, 0.2f, 0, 1, 10.f);
        Generated g;
        std::vector<std::vector<WipeTower::ToolChangeResult>> local_z_result;
        wt.generate_new(g.result, local_z_result);
        g.wall       = wt.get_outer_wall();
        g.brim_width = wt.get_brim_width();
        return g;
    };

    GIVEN("the foundation disabled") {
        Generated g = generate(false, 1, 10.f);
        THEN("no foundation is printed and the brim keeps its width") {
            REQUIRE_FALSE(any_gcode_contains(g.result, "CP SOLID FOUNDATION"));
            REQUIRE(g.brim_width < 4.f);
        }
    }
    GIVEN("a one-layer foundation with 10 mm expansion") {
        Generated plain = generate(false, 1, 10.f);
        Generated g     = generate(true, 1, 10.f);
        THEN("only the first layer carries the foundation") {
            REQUIRE(g.result.size() == 3);
            REQUIRE(layer_gcode_contains(g.result[0], "CP SOLID FOUNDATION"));
            REQUIRE_FALSE(layer_gcode_contains(g.result[1], "CP SOLID FOUNDATION"));
            REQUIRE_FALSE(layer_gcode_contains(g.result[2], "CP SOLID FOUNDATION"));
        }
        THEN("the reported first-layer footprint is the expansion") {
            REQUIRE_THAT(g.brim_width, Catch::Matchers::WithinAbs(10.f, 1e-4));
        }
        THEN("the first layer reaches 10 mm past the wall on each side") {
            REQUIRE(g.wall.count(0.2f) == 1);
            const BoundingBox wall_only = get_extents(g.wall.at(0.2f).front());
            const BoundingBox all       = get_extents(g.wall.at(0.2f));
            // Outer edge of the foundation loop is 10 mm from the wall centreline; the polyline sits half a line inside it.
            const double reach = unscale<double>(wall_only.min.x() - all.min.x());
            REQUIRE(reach > 9.);
            REQUIRE(reach < 10.);
            REQUIRE(tower_depth_mm(g.wall.at(0.2f)) > tower_depth_mm(plain.wall.at(0.2f)) + 10.);
        }
    }
    GIVEN("a two-layer foundation") {
        Generated g = generate(true, 2, 10.f);
        THEN("the first two layers carry the foundation and the third does not") {
            REQUIRE(g.result.size() == 3);
            REQUIRE(layer_gcode_contains(g.result[0], "CP SOLID FOUNDATION"));
            REQUIRE(layer_gcode_contains(g.result[1], "CP SOLID FOUNDATION"));
            REQUIRE_FALSE(layer_gcode_contains(g.result[2], "CP SOLID FOUNDATION"));
        }
    }
    GIVEN("a brim wider than the expansion") {
        Generated g = generate(true, 1, 2.f);
        THEN("the foundation reaches out to the brim width instead") {
            REQUIRE_THAT(g.brim_width, Catch::Matchers::WithinAbs(3.f, 1e-4));
        }
    }
}

SCENARIO("WipeTower2 tapered shell", "[WipeTower2]") {
    // A rectangle-walled tower with the same purge on every layer, so the tower core itself does not
    // change shape and every change of outline comes from the taper.
    auto generate = [](bool taper, float base_offset, float max_angle, int layers, bool foundation = false) {
        FullPrintConfig config = make_full_config();
        config.wipe_tower_wall_type.value              = wtwRectangle;
        config.prime_tower_brim_width.value            = 0.0;
        config.prime_tower_taper.value                 = taper;
        config.prime_tower_taper_base_offset.value     = base_offset;
        config.prime_tower_taper_max_angle.value       = max_angle;
        config.prime_tower_solid_foundation.value      = foundation;
        config.prime_tower_foundation_expansion.value  = 5.0;
        WipeTower2 wt = make_tower(config);
        for (int i = 0; i < layers; ++i)
            wt.plan_toolchange(0.2f * float(i + 1), 0.2f, i % 2, (i + 1) % 2, 10.f);
        std::vector<std::vector<WipeTower::ToolChangeResult>> result, local_z_result;
        wt.generate_new(result, local_z_result);
        return std::make_pair(wt.get_outer_wall(), wt.get_brim_width());
    };
    auto width_at = [](const std::map<float, Polylines> &wall, float z) {
        const BoundingBox box = get_extents(wall.at(z));
        return unscale<double>(box.max.x() - box.min.x());
    };

    GIVEN("taper disabled") {
        auto [plain, plain_brim] = generate(false, 15.f, 10.f, 20);
        THEN("every layer has the same outline") {
            REQUIRE_THAT(width_at(plain, 0.2f), Catch::Matchers::WithinAbs(width_at(plain, 4.0f), 0.01));
        }
    }
    GIVEN("a 15 mm base offset on a tall enough tower") {
        // 100 layers of 0.2 mm: 19.8 mm above the first layer, so 10 degrees allows 3.5 mm of taper.
        // Use a 1 mm base so the taper is limited by the height, not by the angle.
        auto [plain, plain_brim] = generate(false, 1.f, 10.f, 100);
        auto [wall, brim]        = generate(true, 1.f, 10.f, 100);
        const double core = width_at(plain, 0.2f);
        THEN("the first layer is 1 mm wider on each side, measured on the wall centreline") {
            REQUIRE_THAT(width_at(wall, 0.2f), Catch::Matchers::WithinAbs(core + 2.0, 0.05));
        }
        THEN("the reported first-layer footprint includes the shell base") {
            REQUIRE_THAT(brim, Catch::Matchers::WithinAbs(1.f, 1e-3));
        }
        THEN("the shell merges back into the tower by the top") {
            REQUIRE_THAT(width_at(wall, 20.0f), Catch::Matchers::WithinAbs(core, 0.05));
        }
        THEN("the outline never grows going up") {
            double prev = width_at(wall, 0.2f);
            for (int i = 2; i <= 100; ++i) {
                const double w = width_at(wall, 0.2f * float(i));
                CAPTURE(i, w, prev);
                REQUIRE(w <= prev + 1e-3);
                prev = w;
            }
        }
    }
    GIVEN("a base offset the angle limit cannot taper away on a short tower") {
        // 20 layers = 3.8 mm above the first layer; at 10 degrees the shell can only come in ~0.67 mm.
        auto [plain, plain_brim] = generate(false, 15.f, 10.f, 20);
        auto [wall, brim]        = generate(true, 15.f, 10.f, 20);
        const double core = width_at(plain, 0.2f);
        THEN("no layer steps in by more than the angle allows") {
            const double max_step = 2.0 * 0.2 * std::tan(10.0 * M_PI / 180.0) + 0.02;
            for (int i = 2; i <= 20; ++i) {
                const double step = width_at(wall, 0.2f * float(i - 1)) - width_at(wall, 0.2f * float(i));
                CAPTURE(i, step, max_step);
                REQUIRE(step <= max_step);
            }
        }
        THEN("the top stays wider than the tower") {
            REQUIRE(width_at(wall, 4.0f) > core + 2.0 * 14.0);
        }
    }
    GIVEN("a taper with a solid foundation") {
        auto [wall, brim] = generate(true, 10.f, 10.f, 20, true);
        THEN("the foundation expansion is measured from the shell base") {
            REQUIRE_THAT(brim, Catch::Matchers::WithinAbs(15.f, 1e-3));
        }
    }
}

SCENARIO("WipeTower2 adaptive taper follows a shrinking tower", "[WipeTower2]") {
    // Big purges on the first 10 layers and small ones above make the tower core step in abruptly
    // at layer 11 (the core depth follows the purge volume of the layers above it).
    auto generate = [](bool taper) {
        FullPrintConfig config = make_full_config();
        config.wipe_tower_wall_type.value          = wtwRectangle;
        config.prime_tower_brim_width.value        = 0.0;
        config.prime_tower_taper.value             = taper;
        config.prime_tower_taper_base_offset.value = 6.0;
        config.prime_tower_taper_max_angle.value   = 10.0;
        WipeTower2 wt = make_tower(config);
        for (int i = 0; i < 60; ++i)
            wt.plan_toolchange(0.2f * float(i + 1), 0.2f, i % 2, (i + 1) % 2, i < 10 ? 60.f : 10.f);
        std::vector<std::vector<WipeTower::ToolChangeResult>> result, local_z_result;
        wt.generate_new(result, local_z_result);
        return wt.get_outer_wall();
    };
    auto depth_at = [](const std::map<float, Polylines> &wall, int layer) {
        return tower_depth_mm(wall.at(0.2f * float(layer)));
    };

    const std::map<float, Polylines> core  = generate(false);
    const std::map<float, Polylines> shell = generate(true);

    THEN("the tower core itself steps in") {
        REQUIRE(depth_at(core, 10) - depth_at(core, 11) > 1.0);
    }
    THEN("the shell never steps in faster than the maximum taper angle") {
        const double max_step = 2.0 * 0.2 * std::tan(10.0 * M_PI / 180.0) + 0.02;
        for (int i = 2; i <= 60; ++i) {
            const double step = depth_at(shell, i - 1) - depth_at(shell, i);
            CAPTURE(i, step, max_step);
            REQUIRE(step <= max_step);
            REQUIRE(step >= -1e-3); // and never grows
        }
    }
    THEN("the shell always encloses the tower core") {
        for (int i = 1; i <= 60; ++i) {
            CAPTURE(i);
            REQUIRE(depth_at(shell, i) >= depth_at(core, i) - 1e-3);
        }
    }
}

namespace {
// The G-code between "; <tag> START" and "; <tag> END" markers, over all layers' results.
std::vector<std::string> section_lines(const std::vector<WipeTower::ToolChangeResult> &layer, const std::string &tag)
{
    std::vector<std::string> out;
    for (const auto &tcr : layer) {
        std::istringstream in(tcr.gcode);
        std::string line;
        bool inside = false;
        while (std::getline(in, line)) {
            if (line.find("; " + tag + " START") != std::string::npos) { inside = true; continue; }
            if (line.find("; " + tag + " END") != std::string::npos)   { inside = false; continue; }
            if (inside)
                out.push_back(line);
        }
    }
    return out;
}

// Value of a G-code word (X, Y, E, F) on a line, if present.
bool gcode_word(const std::string &line, char word, double &value)
{
    for (size_t i = 0; i + 1 < line.size(); ++i) {
        if (line[i] == ';')
            return false;
        if (line[i] == word && (i == 0 || line[i - 1] == ' ')) {
            value = std::atof(line.c_str() + i + 1);
            return true;
        }
    }
    return false;
}
} // namespace

SCENARIO("WipeTower2 foundation and shell are printed to resist knock-over", "[WipeTower2]") {
    auto generate = [](WipeTowerWallType wall_type, bool foundation, bool taper) {
        FullPrintConfig config = make_full_config();
        config.wipe_tower_wall_type.value             = wall_type;
        config.prime_tower_brim_width.value           = 0.0;
        config.prime_tower_solid_foundation.value     = foundation;
        config.prime_tower_foundation_layers.value    = 2;
        config.prime_tower_foundation_expansion.value = 8.0;
        config.prime_tower_taper.value                = taper;
        config.prime_tower_taper_base_offset.value    = 10.0;
        config.prime_tower_structural_speed.value     = 50.0;
        config.retraction_length.values               = { 0.8, 0.8 };
        WipeTower2 wt = make_tower(config);
        for (int i = 0; i < 30; ++i)
            wt.plan_toolchange(0.2f * float(i + 1), 0.2f, i % 2, (i + 1) % 2, 10.f);
        std::vector<std::vector<WipeTower::ToolChangeResult>> result, local_z_result;
        wt.generate_new(result, local_z_result);
        return std::make_pair(result, wt.get_outer_wall());
    };

    GIVEN("a ribbed tower with a two-layer foundation and a tapered shell") {
        auto [result, wall] = generate(wtwRib, true, true);

        THEN("every long travel inside the foundation and shell retracts first") {
            size_t travels_checked = 0;
            for (size_t layer = 0; layer < result.size(); ++layer) {
                for (const char *tag : { "CP SOLID FOUNDATION", "CP TAPER SHELL" }) {
                    double x = 0., y = 0.;
                    bool   have_pos = false, retracted = false;
                    for (const std::string &line : section_lines(result[layer], tag)) {
                        if (line.rfind("G1", 0) != 0)
                            continue;
                        double nx = x, ny = y, e = 0.;
                        const bool has_x = gcode_word(line, 'X', nx), has_y = gcode_word(line, 'Y', ny);
                        const bool has_e = gcode_word(line, 'E', e);
                        if (has_e && !has_x && !has_y) { retracted = e < 0.; continue; } // retract / unretract
                        if (!has_x && !has_y)
                            continue;
                        if (!has_e && have_pos && std::hypot(nx - x, ny - y) > 1.2) {
                            CAPTURE(layer, tag, line);
                            REQUIRE(retracted);
                            ++travels_checked;
                        }
                        if (has_e && e > 0.)
                            retracted = false;
                        x = nx; y = ny; have_pos = true;
                    }
                }
            }
            REQUIRE(travels_checked > 0); // the check actually ran over some travels
        }

        THEN("the foundation outline is convex, filling between the rib arms") {
            // The foundation's outer loop is the largest outline on the first layer.
            const Polylines &first = wall.at(0.2f);
            const Polyline  *outer = &first.front();
            for (const Polyline &pl : first)
                if (get_extents(pl).area() > get_extents(*outer).area())
                    outer = &pl;
            Polygon outline(outer->points);
            const double hull_area = std::abs(Geometry::convex_hull(outline.points).area());
            REQUIRE_THAT(std::abs(outline.area()), Catch::Matchers::WithinRel(hull_area, 0.01));
        }

        THEN("the shell above the first layer stays within the structural speed limit") {
            size_t moves_checked = 0;
            for (size_t layer = 1; layer < result.size(); ++layer) {
                double feedrate = 0.;
                for (const std::string &line : section_lines(result[layer], "CP TAPER SHELL")) {
                    double f = 0., e = 0., xy = 0.;
                    if (gcode_word(line, 'F', f))
                        feedrate = f;
                    if (line.rfind("G1", 0) == 0 && gcode_word(line, 'E', e) && e > 0. &&
                        (gcode_word(line, 'X', xy) || gcode_word(line, 'Y', xy))) {
                        CAPTURE(layer, line, feedrate);
                        REQUIRE(feedrate <= 50. * 60. + 1e-3);
                        ++moves_checked;
                    }
                }
            }
            REQUIRE(moves_checked > 0);
        }
    }
}
