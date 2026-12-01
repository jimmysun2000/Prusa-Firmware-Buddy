#include <feature/chamber/bed_cooldown_ramp.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <limits>

using buddy::BedCooldownRamp;

TEST_CASE("bed_cooldown_ramp::starts_at_start_temperature") {
    const BedCooldownRamp ramp(100, 10);
    CHECK(ramp.bed_target(0) == 100);
    CHECK(ramp.bed_target(59) == 100);
    CHECK(ramp.bed_target(60) == 99);
}

TEST_CASE("bed_cooldown_ramp::one_degree_per_minute") {
    const BedCooldownRamp ramp(100, 10);
    CHECK(ramp.bed_target(10 * 60) == 90);
    CHECK(ramp.bed_target(49 * 60) == 51);
    CHECK(ramp.bed_target(50 * 60 - 1) == 51);

    // Reaching the end temperature switches the bed off
    CHECK(ramp.bed_target(50 * 60) == 0);
    CHECK(ramp.bed_target(BedCooldownRamp::max_duration_s) == 0);
    CHECK(ramp.ramp_duration_s() == 50 * 60);
}

TEST_CASE("bed_cooldown_ramp::slow_and_fast_rates") {
    const BedCooldownRamp slow(100, 5);
    CHECK(slow.bed_target(120) == 99);
    CHECK(slow.bed_target(119) == 100);
    CHECK(slow.ramp_duration_s() == 100 * 60);
    // The time limit comes first, the bed is still at 70 C then
    CHECK(slow.bed_target(BedCooldownRamp::max_duration_s - 1) == 71);

    const BedCooldownRamp fast(100, 30);
    CHECK(fast.bed_target(20) == 99);
    CHECK(fast.bed_target(19) == 100);
    CHECK(fast.ramp_duration_s() == 1000);
    CHECK(fast.bed_target(999) == 51);
    CHECK(fast.bed_target(1000) == 0);
}

TEST_CASE("bed_cooldown_ramp::fractional_rate") {
    // 1.3 C/min: whole degrees, never ahead of the rate
    const BedCooldownRamp ramp(100, 13);
    CHECK(ramp.bed_target(46) == 100);
    CHECK(ramp.bed_target(47) == 99);
    CHECK(ramp.bed_target(600) == 87);
    CHECK(ramp.ramp_duration_s() == (50 * 600 + 12) / 13);
    CHECK(ramp.bed_target(ramp.ramp_duration_s() - 1) == 51);
    CHECK(ramp.bed_target(ramp.ramp_duration_s()) == 0);
}

TEST_CASE("bed_cooldown_ramp::never_rises") {
    for (uint8_t rate = BedCooldownRamp::min_rate; rate <= BedCooldownRamp::max_rate; rate++) {
        const BedCooldownRamp ramp(110, rate);
        int16_t previous = ramp.bed_target(0);
        CHECK(previous == 110);
        for (uint32_t t = 1; t <= BedCooldownRamp::max_duration_s; t++) {
            const int16_t target = ramp.bed_target(t);
            CHECK(target <= previous);
            CHECK((target == 0 || target > BedCooldownRamp::end_temperature));
            previous = target;
        }
    }
}

TEST_CASE("bed_cooldown_ramp::rate_is_clamped") {
    CHECK(BedCooldownRamp(100, 0).rate() == BedCooldownRamp::min_rate);
    CHECK(BedCooldownRamp(100, 1).rate() == BedCooldownRamp::min_rate);
    CHECK(BedCooldownRamp(100, 200).rate() == BedCooldownRamp::max_rate);
    CHECK(BedCooldownRamp(100, 17).rate() == 17);
}

TEST_CASE("bed_cooldown_ramp::start_at_or_below_end") {
    for (const int16_t start : { int16_t { 50 }, int16_t { 49 }, int16_t { 0 }, int16_t { -5 } }) {
        const BedCooldownRamp ramp(start, 10);
        CHECK(ramp.bed_target(0) == 0);
        CHECK(ramp.ramp_duration_s() == 0);
        CHECK(ramp.minutes_left(0) == 0);
    }

    const BedCooldownRamp just_above(51, 10);
    CHECK(just_above.bed_target(0) == 51);
    CHECK(just_above.bed_target(59) == 51);
    CHECK(just_above.bed_target(60) == 0);
}

TEST_CASE("bed_cooldown_ramp::minutes_left") {
    const BedCooldownRamp ramp(100, 10);
    CHECK(ramp.minutes_left(0) == 50);
    CHECK(ramp.minutes_left(1) == 50);
    CHECK(ramp.minutes_left(60) == 49);
    CHECK(ramp.minutes_left(50 * 60 - 1) == 1);
    CHECK(ramp.minutes_left(50 * 60) == 0);

    // Limited by the time limit
    const BedCooldownRamp slow(100, 5);
    CHECK(slow.minutes_left(0) == 60);
    CHECK(slow.minutes_left(BedCooldownRamp::max_duration_s - 1) == 1);
    CHECK(slow.minutes_left(BedCooldownRamp::max_duration_s) == 0);
}

TEST_CASE("bed_cooldown_ramp::huge_elapsed_time") {
    const BedCooldownRamp ramp(110, 30);
    CHECK(ramp.bed_target(UINT32_MAX) == 0);
    CHECK(ramp.minutes_left(UINT32_MAX) == 0);
}

TEST_CASE("bed_cooldown_ramp::start_temperature_never_above_measured_or_limit") {
    CHECK(BedCooldownRamp::start_temperature(104.9f, 105) == 104);
    CHECK(BedCooldownRamp::start_temperature(105.0f, 105) == 105);
    CHECK(BedCooldownRamp::start_temperature(105.4f, 105) == 105);
    CHECK(BedCooldownRamp::start_temperature(120.0f, 100) == 100);
    CHECK(BedCooldownRamp::start_temperature(88.7f, 105) == 88);

    for (int16_t limit = -10; limit <= 130; limit++) {
        for (int tenths = -100; tenths <= 1400; tenths++) {
            const float measured = tenths / 10.0f;
            const int16_t start = BedCooldownRamp::start_temperature(measured, limit);
            CHECK(start <= limit);
            CHECK(start <= std::max(measured, 0.0f));
        }
    }
}

TEST_CASE("bed_cooldown_ramp::start_temperature_invalid_reading") {
    CHECK(BedCooldownRamp::start_temperature(std::numeric_limits<float>::quiet_NaN(), 105) == 0);
    CHECK(BedCooldownRamp::start_temperature(-std::numeric_limits<float>::infinity(), 105) == 0);
    CHECK(BedCooldownRamp::start_temperature(std::numeric_limits<float>::infinity(), 105) == 105);
}

TEST_CASE("bed_cooldown_ramp::next_target") {
    const BedCooldownRamp ramp(100, 10);
    CHECK(ramp.next_target(0, 100.0f) == 100);
    CHECK(ramp.next_target(60, 99.5f) == 99);

    // The bed is switched off, the cool-down waits for the bed
    CHECK(ramp.next_target(50 * 60, 55.0f) == 0);
    CHECK(ramp.next_target(50 * 60, 50.1f) == 0);
}

TEST_CASE("bed_cooldown_ramp::next_target_over") {
    const BedCooldownRamp ramp(100, 10);

    // At the time limit
    CHECK(ramp.next_target(BedCooldownRamp::max_duration_s - 1, 60.0f) == 0);
    CHECK_FALSE(ramp.next_target(BedCooldownRamp::max_duration_s, 60.0f).has_value());
    CHECK_FALSE(ramp.next_target(UINT32_MAX, 60.0f).has_value());

    // With the bed at or below the end temperature, also while the target is still on
    CHECK_FALSE(ramp.next_target(50 * 60, 50.0f).has_value());
    CHECK_FALSE(ramp.next_target(10, 49.0f).has_value());

    // On an invalid reading
    CHECK_FALSE(ramp.next_target(10, std::numeric_limits<float>::quiet_NaN()).has_value());
}

TEST_CASE("bed_cooldown_ramp::next_target_never_above_start_and_never_rises") {
    for (uint8_t rate = BedCooldownRamp::min_rate; rate <= BedCooldownRamp::max_rate; rate++) {
        const BedCooldownRamp ramp(BedCooldownRamp::start_temperature(104.6f, 105), rate);
        int16_t previous = ramp.start_temperature();
        CHECK(previous == 104);
        for (uint32_t t = 0; t <= BedCooldownRamp::max_duration_s; t++) {
            const auto target = ramp.next_target(t, 80.0f);
            if (!target.has_value()) {
                CHECK(t == BedCooldownRamp::max_duration_s);
                break;
            }
            CHECK(*target <= previous);
            previous = *target;
        }
    }
}

TEST_CASE("bed_cooldown_ramp::is_overridden") {
    CHECK_FALSE(BedCooldownRamp::is_overridden(98, 98));
    CHECK_FALSE(BedCooldownRamp::is_overridden(0, 0));
    CHECK(BedCooldownRamp::is_overridden(0, 98));
    CHECK(BedCooldownRamp::is_overridden(110, 98));
    CHECK(BedCooldownRamp::is_overridden(60, 0));
}

TEST_CASE("bed_cooldown_ramp::may_start") {
    CHECK(BedCooldownRamp::may_start(105, 104.6f));
    CHECK(BedCooldownRamp::may_start(51, 50.1f));

    // Never switches on a bed that is off or about to be
    CHECK_FALSE(BedCooldownRamp::may_start(0, 104.6f));
    CHECK_FALSE(BedCooldownRamp::may_start(50, 104.6f));
    CHECK_FALSE(BedCooldownRamp::may_start(-5, 104.6f));

    // Nothing to cool down
    CHECK_FALSE(BedCooldownRamp::may_start(105, 50.0f));
    CHECK_FALSE(BedCooldownRamp::may_start(105, 20.0f));

    // Invalid reading
    CHECK_FALSE(BedCooldownRamp::may_start(105, std::numeric_limits<float>::quiet_NaN()));
}

TEST_CASE("bed_cooldown_ramp::start_temperature_for") {
    // Neither the limit nor the bed target nor the measured bed can be dropped
    CHECK(BedCooldownRamp::start_temperature_for(105, 100, 104.6f) == 100);
    CHECK(BedCooldownRamp::start_temperature_for(95, 105, 104.6f) == 95);
    CHECK(BedCooldownRamp::start_temperature_for(110, 105, 88.7f) == 88);
    CHECK(BedCooldownRamp::start_temperature_for(INT16_MAX, 105, 105.4f) == 105);
    CHECK(BedCooldownRamp::start_temperature_for(105, 105, std::numeric_limits<float>::quiet_NaN()) == 0);

    for (int16_t limit = 40; limit <= 130; limit += 3) {
        for (int16_t bed_target = 40; bed_target <= 130; bed_target += 2) {
            for (int tenths = 300; tenths <= 1400; tenths += 7) {
                const float measured = tenths / 10.0f;
                const int16_t start = BedCooldownRamp::start_temperature_for(limit, bed_target, measured);
                CHECK(start <= limit);
                CHECK(start <= bed_target);
                CHECK(start <= measured);
            }
        }
    }
}
