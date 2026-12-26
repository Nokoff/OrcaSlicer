#include <catch2/catch_test_macros.hpp>

#include "libslic3r/CustomGCode.hpp"

using namespace Slic3r;

TEST_CASE("Custom layer tool changes keep mixed virtual filament ids", "[CustomGCode]")
{
    CustomGCode::Info info;
    info.gcodes.emplace_back(CustomGCode::Item{1.25, CustomGCode::ToolChange, 5, "", ""});

    const auto tool_changes = CustomGCode::custom_tool_changes(info, 6);

    REQUIRE(tool_changes.size() == 1);
    CHECK_THAT(tool_changes.front().first, WithinRel(1.25, 0.001));
    CHECK(tool_changes.front().second == 5u);
}

TEST_CASE("Custom layer tool changes still clamp stale filament ids", "[CustomGCode]")
{
    CustomGCode::Info info;
    info.gcodes.emplace_back(CustomGCode::Item{2.0, CustomGCode::ToolChange, 7, "", ""});

    const auto tool_changes = CustomGCode::custom_tool_changes(info, 6);

    REQUIRE(tool_changes.size() == 1);
    CHECK(tool_changes.front().second == 1u);
}

TEST_CASE("Tool changes follow the filaments when one is deleted", "[CustomGCode]")
{
    std::vector<CustomGCode::Item> gcodes{
        {1.0, CustomGCode::ToolChange, 1, "", ""},
        {2.0, CustomGCode::ToolChange, 2, "", ""},
        {3.0, CustomGCode::PausePrint, 2, "", "pause"},
        {4.0, CustomGCode::ToolChange, 3, "", ""},
        {5.0, CustomGCode::ToolChange, 2, "", ""},
    };
    std::vector<double> heights;
    std::vector<int>    filaments;
    const auto remap = [&](int replacement) {
        CustomGCode::remap_tool_changes(gcodes, 2, [replacement](int old) { return old == 2 ? replacement : old > 2 ? old - 1 : old; });
        for (const CustomGCode::Item& item : gcodes) {
            heights.push_back(item.print_z);
            filaments.push_back(item.extruder);
        }
    };

    SECTION("without a replacement its tool changes are dropped") {
        remap(0);
        CHECK(heights == std::vector<double>{1., 3., 4.});
        CHECK(filaments == std::vector<int>{1, 2, 2});
    }
    SECTION("with a replacement all of its tool changes are redirected") {
        remap(1);
        CHECK(heights == std::vector<double>{1., 2., 3., 4., 5.});
        CHECK(filaments == std::vector<int>{1, 1, 2, 2, 1});
    }
}
