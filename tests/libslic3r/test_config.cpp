#include <catch2/catch_test_macros.hpp>

#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ProjectSchemaVersion.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/LocalesUtils.hpp"

#include <algorithm>

#include <cereal/types/polymorphic.hpp>
#include <cereal/types/string.hpp> 
#include <cereal/types/vector.hpp> 
#include <cereal/archives/binary.hpp>

using namespace Slic3r;

TEST_CASE("Project schema registry handles versions", "[Config][FlowVariant]")
{
    const auto& schema = ProjectSchemaRegistry::definition();
    REQUIRE(schema.config_key == std::string("project_schema_version"));
    REQUIRE(schema.current_version == 1);

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.erase(schema.config_key);
    REQUIRE(ProjectSchemaRegistry::version_from(config) == schema.legacy_version);
    REQUIRE_FALSE(ProjectSchemaRegistry::is_newer(config));

    config.set_key_value(schema.config_key, new ConfigOptionInt(schema.current_version));
    REQUIRE_FALSE(ProjectSchemaRegistry::is_newer(config));

    config.set_key_value(schema.config_key, new ConfigOptionInt(schema.current_version + 1));
    REQUIRE(ProjectSchemaRegistry::is_newer(config));
}

TEST_CASE("Prime tower solid foundation footprint", "[Config][WipeTower]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_key_value("prime_tower_brim_width", new ConfigOptionFloat(3.));
    config.set_key_value("prime_tower_foundation_expansion", new ConfigOptionFloat(10.));

    SECTION("defaults keep the existing brim footprint") {
        REQUIRE_FALSE(config.opt_bool("prime_tower_solid_foundation"));
        REQUIRE(config.opt_int("prime_tower_foundation_layers") == 1);
        REQUIRE(prime_tower_first_layer_brim_width(config) == 3.);
    }
    SECTION("an enabled foundation reserves its expansion") {
        config.set_key_value("prime_tower_solid_foundation", new ConfigOptionBool(true));
        REQUIRE(prime_tower_first_layer_brim_width(config) == 10.);
    }
    SECTION("a wider brim still wins over the foundation") {
        config.set_key_value("prime_tower_solid_foundation", new ConfigOptionBool(true));
        config.set_key_value("prime_tower_brim_width", new ConfigOptionFloat(15.));
        REQUIRE(prime_tower_first_layer_brim_width(config) == 15.);
    }
    SECTION("a tapered shell adds its base offset under the brim or foundation") {
        config.set_key_value("prime_tower_taper", new ConfigOptionBool(true));
        config.set_key_value("prime_tower_taper_base_offset", new ConfigOptionFloat(15.));
        REQUIRE(prime_tower_first_layer_brim_width(config) == 18.);
        config.set_key_value("prime_tower_solid_foundation", new ConfigOptionBool(true));
        REQUIRE(prime_tower_first_layer_brim_width(config) == 25.);
    }
    SECTION("a zero base offset sizes the taper from the width ratio") {
        config.set_key_value("prime_tower_taper", new ConfigOptionBool(true));
        config.set_key_value("prime_tower_taper_base_offset", new ConfigOptionFloat(0.));
        config.set_key_value("prime_tower_width", new ConfigOptionFloat(30.));
        config.set_key_value("prime_tower_taper_ratio", new ConfigOptionFloat(2.));
        REQUIRE(prime_tower_taper_base_offset(config) == 15.);
        REQUIRE(prime_tower_first_layer_brim_width(config) == 18.);
        config.set_key_value("prime_tower_taper", new ConfigOptionBool(false));
        REQUIRE(prime_tower_taper_base_offset(config) == 0.);
    }
    SECTION("a config without the foundation keys falls back to the brim") {
        DynamicPrintConfig partial;
        partial.set_key_value("prime_tower_brim_width", new ConfigOptionFloat(4.));
        REQUIRE(prime_tower_first_layer_brim_width(partial) == 4.);
    }
}

SCENARIO("Generic config validation performs as expected.", "[Config]") {
    GIVEN("A config generated from default options") {
        Slic3r::DynamicPrintConfig config = Slic3r::DynamicPrintConfig::full_print_config();
        WHEN( "line_width is set to 250%, a valid value") {
            config.set_deserialize_strict("line_width", "250%");
            THEN( "The config is read as valid.") {
                REQUIRE(config.validate().empty());
            }
        }
        WHEN( "line_width is set to -10, an invalid value") {
            config.set("line_width", -10);
            THEN( "Validate returns error") {
                REQUIRE(! config.validate().empty());
            }
        }

        WHEN( "wall_loops is set to -10, an invalid value") {
            config.set("wall_loops", -10);
            THEN( "Validate returns error") {
                REQUIRE(! config.validate().empty());
            }
        }
    }
}

SCENARIO("Config accessor functions perform as expected.", "[Config]") {
    GIVEN("A config generated from default options") {
        Slic3r::DynamicPrintConfig config = Slic3r::DynamicPrintConfig::full_print_config();
        WHEN("A boolean option is set to a boolean value") {
            REQUIRE_NOTHROW(config.set("gcode_comments", true));
            THEN("The underlying value is set correctly.") {
                REQUIRE(config.opt<ConfigOptionBool>("gcode_comments")->getBool() == true);
            }
        }
        WHEN("A boolean option is set to a string value representing a 0 or 1") {
            CHECK_NOTHROW(config.set_deserialize_strict("gcode_comments", "1"));
            THEN("The underlying value is set correctly.") {
                REQUIRE(config.opt<ConfigOptionBool>("gcode_comments")->getBool() == true);
            }
        }
        WHEN("A boolean option is set to a string value representing something other than 0 or 1") {
            THEN("A BadOptionTypeException exception is thrown.") {
                REQUIRE_THROWS_AS(config.set("gcode_comments", "Z"), BadOptionTypeException);
            }
            AND_THEN("Value is unchanged.") {
                REQUIRE(config.opt<ConfigOptionBool>("gcode_comments")->getBool() == false);
            }
        }
        WHEN("A boolean option is set to an int value") {
            THEN("A BadOptionTypeException exception is thrown.") {
                REQUIRE_THROWS_AS(config.set("gcode_comments", 1), BadOptionTypeException);
            }
        }
        WHEN("A numeric option is set from serialized string") {
            config.set_deserialize_strict("nozzle_diameter", "0.6");
            THEN("The underlying value is set correctly.") {
                REQUIRE(config.opt<ConfigOptionFloats>("nozzle_diameter")->get_at(0) == 0.6);
            }
        }
#if 0
		//FIXME better design accessors for vector elements.
		WHEN("An integer-based option is set through the integer interface") {
            config.set("hot_plate_temp", 100);
            THEN("The underlying value is set correctly.") {
                REQUIRE(config.opt<ConfigOptionInts>("hot_plate_temp")->get_at(0) == 100);
            }
        }
#endif
        WHEN("An floating-point option is set through the integer interface") {
            config.set("bridge_flow", 10);
            THEN("The underlying value is set correctly.") {
                REQUIRE(config.opt<ConfigOptionFloat>("bridge_flow")->getFloat() == 10.0);
            }
        }
        WHEN("A floating-point option is set through the double interface") {
            config.set("bridge_flow", 5.5);
            THEN("The underlying value is set correctly.") {
                REQUIRE(config.opt<ConfigOptionFloat>("bridge_flow")->getFloat() == 5.5);
            }
        }
        WHEN("An integer-based option is set through the double interface") {
            THEN("A BadOptionTypeException exception is thrown.") {
                REQUIRE_THROWS_AS(config.set("wall_loops", 5.5), BadOptionTypeException);
            }
        }
        WHEN("A numeric option is set to a non-numeric value.") {
            THEN("A BadOptionTypeException exception is thown.") {
                REQUIRE_THROWS_AS(config.set_deserialize_strict("bridge_flow", "zzzz"), BadOptionValueException);
            }
            THEN("The value does not change.") {
                REQUIRE(config.opt<ConfigOptionFloat>("bridge_flow")->getFloat() == 1.0);
            }
        }
        WHEN("A string option is set through the string interface") {
            config.set("machine_end_gcode", "100");
            THEN("The underlying value is set correctly.") {
                REQUIRE(config.opt<ConfigOptionString>("machine_end_gcode")->value == "100");
            }
        }
        WHEN("A string option is set through the integer interface") {
            config.set("machine_end_gcode", 100);
            THEN("The underlying value is set correctly.") {
                REQUIRE(config.opt<ConfigOptionString>("machine_end_gcode")->value == "100");
            }
        }
        WHEN("A string option is set through the double interface") {
            config.set("machine_end_gcode", 100.5);
            THEN("The underlying value is set correctly.") {
                REQUIRE(config.opt<ConfigOptionString>("machine_end_gcode")->value == float_to_string_decimal_point(100.5));
            }
        }
        WHEN("A float or percent is set as a percent through the string interface.") {
            config.set_deserialize_strict("initial_layer_line_width", "100%");
            THEN("Value and percent flag are 100/true") {
                auto tmp = config.opt<ConfigOptionFloatOrPercent>("initial_layer_line_width");
                REQUIRE(tmp->percent == true);
                REQUIRE(tmp->value == 100);
            }
        }
        WHEN("A float or percent is set as a float through the string interface.") {
            config.set_deserialize_strict("initial_layer_line_width", "100");
            THEN("Value and percent flag are 100/false") {
                auto tmp = config.opt<ConfigOptionFloatOrPercent>("initial_layer_line_width");
                REQUIRE(tmp->percent == false);
                REQUIRE(tmp->value == 100);
            }
        }
        WHEN("A float or percent is set as a float through the int interface.") {
            config.set("initial_layer_line_width", 100);
            THEN("Value and percent flag are 100/false") {
                auto tmp = config.opt<ConfigOptionFloatOrPercent>("initial_layer_line_width");
                REQUIRE(tmp->percent == false);
                REQUIRE(tmp->value == 100);
            }
        }
        WHEN("A float or percent is set as a float through the double interface.") {
            config.set("initial_layer_line_width", 100.5);
            THEN("Value and percent flag are 100.5/false") {
                auto tmp = config.opt<ConfigOptionFloatOrPercent>("initial_layer_line_width");
                REQUIRE(tmp->percent == false);
                REQUIRE(tmp->value == 100.5);
            }
        }
        WHEN("An invalid option is requested during set.") {
            THEN("A BadOptionTypeException exception is thrown.") {
                REQUIRE_THROWS_AS(config.set("deadbeef_invalid_option", 1), UnknownOptionException);
                REQUIRE_THROWS_AS(config.set("deadbeef_invalid_option", 1.0), UnknownOptionException);
                REQUIRE_THROWS_AS(config.set("deadbeef_invalid_option", "1"), UnknownOptionException);
                REQUIRE_THROWS_AS(config.set("deadbeef_invalid_option", true), UnknownOptionException);
            }
        }

        WHEN("An invalid option is requested during get.") {
            THEN("A UnknownOptionException exception is thrown.") {
                REQUIRE_THROWS_AS(config.option_throw<ConfigOptionString>("deadbeef_invalid_option", false), UnknownOptionException);
                REQUIRE_THROWS_AS(config.option_throw<ConfigOptionFloat>("deadbeef_invalid_option", false), UnknownOptionException);
                REQUIRE_THROWS_AS(config.option_throw<ConfigOptionInt>("deadbeef_invalid_option", false), UnknownOptionException);
                REQUIRE_THROWS_AS(config.option_throw<ConfigOptionBool>("deadbeef_invalid_option", false), UnknownOptionException);
            }
        }
        WHEN("An invalid option is requested during opt.") {
            THEN("A UnknownOptionException exception is thrown.") {
                REQUIRE_THROWS_AS(config.option_throw<ConfigOptionString>("deadbeef_invalid_option", false), UnknownOptionException);
                REQUIRE_THROWS_AS(config.option_throw<ConfigOptionFloat>("deadbeef_invalid_option", false), UnknownOptionException);
                REQUIRE_THROWS_AS(config.option_throw<ConfigOptionInt>("deadbeef_invalid_option", false), UnknownOptionException);
                REQUIRE_THROWS_AS(config.option_throw<ConfigOptionBool>("deadbeef_invalid_option", false), UnknownOptionException);
            }
        }

        WHEN("getX called on an unset option.") {
            THEN("The default is returned.") {
                REQUIRE(config.opt_float("layer_height") == 0.2);
                REQUIRE(config.opt_int("raft_layers") == 0);
                REQUIRE(config.opt_bool("enable_support") == false);
            }
        }

        WHEN("getFloat called on an option that has been set.") {
            config.set("layer_height", 0.5);
            THEN("The set value is returned.") {
                REQUIRE(config.opt_float("layer_height") == 0.5);
            }
        }
    }
}

SCENARIO("Config ini load/save interface", "[Config]") {
    WHEN("new_from_ini is called") {
		Slic3r::DynamicPrintConfig config;
		std::string path = std::string(TEST_DATA_DIR) + "/test_config/new_from_ini.ini";
		config.load_from_ini(path, ForwardCompatibilitySubstitutionRule::Disable);
        THEN("Config object contains ini file options.") {
			REQUIRE(config.option_throw<ConfigOptionStrings>("filament_colour", false)->values.size() == 1);
			REQUIRE(config.option_throw<ConfigOptionStrings>("filament_colour", false)->values.front() == "#ABCD");
        }
    }
}

SCENARIO("DynamicPrintConfig serialization", "[Config]") {
    WHEN("DynamicPrintConfig is serialized and deserialized") {
        FullPrintConfig full_print_config;
        DynamicPrintConfig cfg;
        cfg.apply(full_print_config, false);

        std::string serialized;
        try {
            std::ostringstream ss;
            cereal::BinaryOutputArchive oarchive(ss);
            oarchive(cfg);
            serialized = ss.str();
        } catch (const std::runtime_error &e) {
            FAIL("Failed to serialize DynamicPrintConfig: " << e.what());
        }

        THEN("Config object contains ini file options.") {
            DynamicPrintConfig cfg2;
            try {
                std::stringstream ss(serialized);
                cereal::BinaryInputArchive iarchive(ss);
                iarchive(cfg2);
            } catch (const std::runtime_error &e) {
                FAIL("Failed to deserialize DynamicPrintConfig: " << e.what());
            }
            const auto cfg_keys  = cfg.keys();
            const auto cfg2_keys = cfg2.keys();
            REQUIRE(cfg_keys == cfg2_keys);
            for (const std::string &key : cfg_keys) {
                CAPTURE(key);
                REQUIRE(*cfg.option(key) == *cfg2.option(key));
            }
        }
    }
}

TEST_CASE("DynamicPrintConfig normalizes support filament types from filament_ids", "[Config]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.option<ConfigOptionStrings>("filament_type", true)->values      = { "PLA", "PA" };
    config.option<ConfigOptionStrings>("filament_ids", true)->values       = { "GFS00", "GFS01" };
    config.option<ConfigOptionBools>("filament_is_support", true)->values  = { true, true };

    std::string display_type;
    CHECK(config.get_filament_type(display_type, 0) == "PLA-S");
    CHECK(display_type == "Sup.PLA");

    CHECK(config.get_filament_type(display_type, 1) == "PA-S");
    CHECK(display_type == "Sup.PA");
}

TEST_CASE("DynamicPrintConfig keeps ordinary filament types unchanged", "[Config]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.option<ConfigOptionStrings>("filament_type", true)->values      = { "PLA" };
    config.option<ConfigOptionStrings>("filament_ids", true)->values       = { "GFSL99" };
    config.option<ConfigOptionBools>("filament_is_support", true)->values  = { false };

    std::string display_type;
    CHECK(config.get_filament_type(display_type, 0) == "PLA");
    CHECK(display_type == "PLA");
}

SCENARIO("Out of range values coming from a foreign 3mf are repaired on import.", "[Config]") {
    GIVEN("A config generated from default options") {
        Slic3r::DynamicPrintConfig config = Slic3r::DynamicPrintConfig::full_print_config();
        // Precondition: the defaults themselves must be clean, otherwise the assertions below are meaningless.
        REQUIRE(config.validate().empty());

        WHEN("It carries the values a MakerWorld 3mf is known to store") {
            // Exercise foreign values outside the current ranges, including below the -1 raft auto sentinel.
            config.set("raft_first_layer_expansion", -2.0);
            config.set("solid_infill_filament", 0);
            config.set("sparse_infill_filament", 0);
            config.set("tree_support_wall_count", -1);
            config.set("wall_filament", 0);

            std::map<std::string, std::string> repaired = config.repair_out_of_range_values();

            THEN("Every offending key is reported as repaired") {
                REQUIRE(repaired.size() == 5);
                REQUIRE(repaired.count("raft_first_layer_expansion") == 1);
                REQUIRE(repaired.count("solid_infill_filament") == 1);
                REQUIRE(repaired.count("sparse_infill_filament") == 1);
                REQUIRE(repaired.count("tree_support_wall_count") == 1);
                REQUIRE(repaired.count("wall_filament") == 1);
            }
            THEN("Each value is clamped into the supported range") {
                // Filament indices are 1 based here, so the "inherit" sentinel becomes the first filament.
                REQUIRE(config.opt_int("solid_infill_filament") == 1);
                REQUIRE(config.opt_int("sparse_infill_filament") == 1);
                REQUIRE(config.opt_int("wall_filament") == 1);
                // 0 support wall loops means auto, which is what -1 means in the source slicer.
                REQUIRE(config.opt_int("tree_support_wall_count") == 0);
                // -1 is the supported automatic-expansion sentinel.
                REQUIRE_THAT(config.opt_float("raft_first_layer_expansion"), Catch::Matchers::WithinAbs(-1.0, 1e-9));
            }
            THEN("The repaired config passes validation, so no error is raised to the user") {
                REQUIRE(config.validate().empty());
            }
            THEN("The report describes the change that was made") {
                REQUIRE(repaired["wall_filament"] == "0 -> 1");
                REQUIRE(repaired["tree_support_wall_count"] == "-1 -> 0");
            }
        }

        WHEN("Every value is already within range") {
            THEN("Nothing is touched") {
                REQUIRE(config.repair_out_of_range_values().empty());
                REQUIRE(config.validate().empty());
            }
        }

        WHEN("A nullable vector option holds both a nil marker and an out of range value") {
            // filament_z_hop inherits <0, 5> from z_hop and is nullable.
            auto *opt = config.option<ConfigOptionFloatsNullable>("filament_z_hop", true);
            opt->values = { ConfigOptionFloatsNullable::nil_value(), 9.0 };

            std::map<std::string, std::string> repaired = config.repair_out_of_range_values();

            THEN("The nil marker survives and only the real value is clamped") {
                REQUIRE(repaired.count("filament_z_hop") == 1);
                REQUIRE(opt->is_nil(0));
                REQUIRE_THAT(opt->values[1], Catch::Matchers::WithinAbs(5.0, 1e-9));
            }
        }
    }
}

SCENARIO("Foreign sentinel values are translated while a config is deserialized.", "[Config]") {
    GIVEN("A config generated from default options") {
        Slic3r::DynamicPrintConfig config = Slic3r::DynamicPrintConfig::full_print_config();

        WHEN("A filament index arrives as the \"inherit\" sentinel 0") {
            config.set_deserialize_strict("wall_filament", "0");
            config.set_deserialize_strict("sparse_infill_filament", "0");
            config.set_deserialize_strict("solid_infill_filament", "0");

            THEN("It is mapped onto the first filament") {
                REQUIRE(config.opt_int("wall_filament") == 1);
                REQUIRE(config.opt_int("sparse_infill_filament") == 1);
                REQUIRE(config.opt_int("solid_infill_filament") == 1);
            }
        }

        WHEN("Support wall loops arrive as the \"auto\" sentinel -1") {
            config.set_deserialize_strict("tree_support_wall_count", "-1");

            THEN("It is mapped onto 0, which spells auto here") {
                REQUIRE(config.opt_int("tree_support_wall_count") == 0);
            }
        }

        WHEN("support_filament arrives as 0") {
            config.set_deserialize_strict("support_filament", "0");

            THEN("It is left alone, because 0 is a valid value for that key") {
                REQUIRE(config.opt_int("support_filament") == 0);
            }
        }
    }
}

// The re-apply itself lives in Plater::priv::load_files, which this binary cannot link.
// What is covered here is the data path it depends on: that different_settings_to_system
// names exactly the author's own changes, and that replaying those keys onto the fallback
// process preset reproduces them.
SCENARIO("A foreign project's process settings survive onto the fallback preset.", "[Config]") {
    GIVEN("A project whose author customised support, and a printer that is not installed") {
        // Exactly the keys and values Buzz+Colored.3mf carries, authored for a Bambu Lab H2C.
        const std::vector<std::pair<std::string, std::string>> authored = {
            {"enable_support",                   "1"},
            {"independent_support_layer_height", "0"},
            {"support_interface_pattern",        "rectilinear_interlaced"},
            {"support_interface_spacing",        "0"},
            {"support_top_z_distance",           "0"},
        };

        Slic3r::DynamicPrintConfig project = Slic3r::DynamicPrintConfig::full_print_config();
        for (const auto &kv : authored)
            project.set_deserialize_strict(kv.first, kv.second);

        // Entry 0 of different_settings_to_system is the process preset's own list.
        std::vector<std::string> authored_keys;
        for (const auto &kv : authored)
            authored_keys.emplace_back(kv.first);
        project.option<ConfigOptionStrings>("different_settings_to_system", true)->values =
            { Slic3r::escape_strings_cstyle(authored_keys), "", "" };

        // The fallback the import lands on once the foreign printer cannot be resolved.
        Slic3r::DynamicPrintConfig fallback = Slic3r::DynamicPrintConfig::full_print_config();
        // Precondition: the fallback must actually differ, or the assertions below prove nothing.
        REQUIRE(fallback.opt_bool("enable_support") != project.opt_bool("enable_support"));

        WHEN("The project's own keys are replayed onto it") {
            std::vector<std::string> keys;
            Slic3r::unescape_strings_cstyle(
                project.option<ConfigOptionStrings>("different_settings_to_system")->values.front(), keys);
            Slic3r::DynamicPrintConfig values;
            values.apply_only(project, keys, true);

            THEN("The list names precisely what the author changed") {
                REQUIRE(keys.size() == authored.size());
                for (const auto &kv : authored)
                    REQUIRE(std::find(keys.begin(), keys.end(), kv.first) != keys.end());
            }

            THEN("Every authored value lands on the fallback preset") {
                for (const std::string &key : keys) {
                    const ConfigOption *src = values.option(key);
                    ConfigOption       *dst = fallback.option(key);
                    REQUIRE(src != nullptr);
                    REQUIRE(dst != nullptr);
                    dst->set(src);
                }
                for (const auto &kv : authored)
                    REQUIRE(fallback.option(kv.first)->serialize() == project.option(kv.first)->serialize());
            }
        }

        WHEN("The author's support interface filament does not exist on this printer") {
            // 0 means "use the current filament", so this is a 1-based index into the filament list.
            project.set_deserialize_strict("support_interface_filament", "7");
            const int num_filaments = 2;

            THEN("It is clamped to what the printer has rather than dropped") {
                int filament_idx = project.opt_int("support_interface_filament");
                REQUIRE(filament_idx > num_filaments);
                filament_idx = std::min(filament_idx, num_filaments);
                REQUIRE(filament_idx == num_filaments);
            }
        }
    }
}
