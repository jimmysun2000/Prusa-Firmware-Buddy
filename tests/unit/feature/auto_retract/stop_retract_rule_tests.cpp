#include <feature/auto_retract/stop_retract_rule.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>

using namespace buddy::stop_retract;

namespace {

/// Every condition holds
constexpr Conditions allowed {
    .requested = true,
    .entry = Entry::printing,
    .file_print = true,
    .crash_at_stop = false,
    .warning_shown = false,
    .check_failed = false,
    .filament_dialog_open = false,
    .z_homed = true,
    .clearance = target_clearance,
    .toolchanger_enabled = true,
    .auto_retract_enabled = true,
    .dry_run = false,
    .other_tool_needs_retract = true,
};

/// Number of boolean inputs walked through by the truth table test
constexpr unsigned bool_inputs = 11;

/// \returns conditions with the boolean inputs set from the bits of \p bits, the entry \p entry and the clearance \p clearance
Conditions from_bits(uint32_t bits, Entry entry, float clearance) {
    const auto bit = [&](unsigned i) { return ((bits >> i) & 1) != 0; };
    return {
        .requested = bit(0),
        .entry = entry,
        .file_print = bit(1),
        .crash_at_stop = bit(2),
        .warning_shown = bit(3),
        .check_failed = bit(4),
        .filament_dialog_open = bit(10),
        .z_homed = bit(5),
        .clearance = clearance,
        .toolchanger_enabled = bit(6),
        .auto_retract_enabled = bit(7),
        .dry_run = bit(8),
        .other_tool_needs_retract = bit(9),
    };
}

} // namespace

TEST_CASE("stop_retract_rule::defaults_deny") {
    CHECK_FALSE(may_retract_tools(Conditions {}));
}

TEST_CASE("stop_retract_rule::allowed_when_every_condition_holds") {
    CHECK(may_retract_tools(allowed));

    for (const Entry entry : { Entry::printing, Entry::finishing, Entry::paused }) {
        Conditions c = allowed;
        c.entry = entry;
        CHECK(may_retract_tools(c));
    }
}

TEST_CASE("stop_retract_rule::each_condition_alone_denies") {
    const auto denied = [](auto change) {
        Conditions c = allowed;
        change(c);
        return !may_retract_tools(c);
    };

    CHECK(denied([](Conditions &c) { c.requested = false; }));
    CHECK(denied([](Conditions &c) { c.entry = Entry::other; }));
    CHECK(denied([](Conditions &c) { c.file_print = false; }));
    CHECK(denied([](Conditions &c) { c.crash_at_stop = true; }));
    CHECK(denied([](Conditions &c) { c.warning_shown = true; }));
    CHECK(denied([](Conditions &c) { c.check_failed = true; }));
    CHECK(denied([](Conditions &c) { c.filament_dialog_open = true; }));
    CHECK(denied([](Conditions &c) { c.z_homed = false; }));
    CHECK(denied([](Conditions &c) { c.clearance = min_clearance - 0.01f; }));
    CHECK(denied([](Conditions &c) { c.clearance = NAN; }));
    CHECK(denied([](Conditions &c) { c.toolchanger_enabled = false; }));
    CHECK(denied([](Conditions &c) { c.auto_retract_enabled = false; }));
    CHECK(denied([](Conditions &c) { c.dry_run = true; }));
    CHECK(denied([](Conditions &c) { c.other_tool_needs_retract = false; }));
}

TEST_CASE("stop_retract_rule::truth_table") {
    // Bits of the inputs that must be set; the others (crash, warning, failed check, dry run, filament dialog) must be clear
    constexpr uint32_t required = (1u << 0) | (1u << 1) | (1u << 5) | (1u << 6) | (1u << 7) | (1u << 9);

    unsigned allowed_count = 0;
    for (uint32_t bits = 0; bits < (1u << bool_inputs); bits++) {
        for (const Entry entry : { Entry::other, Entry::printing, Entry::finishing, Entry::paused }) {
            for (const float clearance : { 0.f, min_clearance - 0.01f, min_clearance, target_clearance }) {
                const bool expected = bits == required && entry != Entry::other && clearance >= min_clearance;
                CHECK(may_retract_tools(from_bits(bits, entry, clearance)) == expected);
                allowed_count += expected;
            }
        }
    }

    // One combination of the booleans, three entries and two clearances
    CHECK(allowed_count == 3 * 2);
}

TEST_CASE("stop_retract_rule::clearance_boundary") {
    Conditions c = allowed;
    c.clearance = min_clearance;
    CHECK(may_retract_tools(c));
    c.clearance = 0;
    CHECK_FALSE(may_retract_tools(c));
    c.clearance = -5;
    CHECK_FALSE(may_retract_tools(c));
}

TEST_CASE("stop_retract_rule::target_z") {
    constexpr float z_max = 360;

    // Mid-print: 50 mm above the highest printed layer
    CHECK(target_z(30, 10, z_max) == 60);

    // Before the first layer nothing is printed yet
    CHECK(target_z(40, 0, z_max) == 50);

    // Never lowers the nozzle towards the print
    CHECK(target_z(80, 10, z_max) == 80);

    // Near the top of the build volume the lift is cut short at the maximum height
    CHECK(target_z(330, 320, z_max) == z_max);
    CHECK(target_z(z_max, 345, z_max) == z_max);
}

TEST_CASE("stop_retract_rule::clearance_near_the_top") {
    constexpr float z_max = 360;
    const auto clearance = [&](float current_z, float max_printed_z) {
        return target_z(current_z, max_printed_z, z_max) - max_printed_z;
    };

    // Full clearance while the height allows it
    CHECK(clearance(330, 310) == target_clearance);

    // Cut short, still enough
    CHECK(clearance(340, 320) == 40);
    CHECK(clearance(z_max, z_max - min_clearance) == min_clearance);

    // Too little: the whole sequence is skipped
    Conditions c = allowed;
    c.clearance = clearance(z_max, 345);
    CHECK(c.clearance == 15);
    CHECK_FALSE(may_retract_tools(c));
}

TEST_CASE("stop_retract_rule::plain_stop_wins") {
    // Whichever came first
    CHECK(combine_stops(Stop::plain, Stop::retracting) == Stop::plain);
    CHECK(combine_stops(Stop::retracting, Stop::plain) == Stop::plain);

    // The same stop again, such as the print screen sending its stop a second time
    CHECK(combine_stops(Stop::plain, Stop::plain) == Stop::plain);
    CHECK(combine_stops(Stop::retracting, Stop::retracting) == Stop::retracting);

    // Nothing pending
    CHECK(combine_stops(Stop::none, Stop::plain) == Stop::plain);
    CHECK(combine_stops(Stop::none, Stop::retracting) == Stop::retracting);
    CHECK(combine_stops(Stop::plain, Stop::none) == Stop::plain);
    CHECK(combine_stops(Stop::retracting, Stop::none) == Stop::retracting);
    CHECK(combine_stops(Stop::none, Stop::none) == Stop::none);
}
