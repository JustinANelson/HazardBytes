#include "hb/calc/calc.hpp"

#include <cmath>
#include <iostream>

#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL [" << __LINE__ << "]: " #c << '\n'; return 1; } } while (0)

int main() {
    double inches = 0.0;
    CHECK(hb::calc::eval_imperial_expr("14'-7 3/8\" + 8'-11 5/16\"", inches));
    CHECK(hb::calc::format_feet_inches(inches, 16) == "23'-6 11/16\"");

    CHECK(hb::calc::eval_imperial_expr("24'-0\" - 3'-6 1/2\"", inches));
    CHECK(hb::calc::format_feet_inches(inches, 16) == "20'-5 1/2\"");

    // Shorthand formats
    CHECK(hb::calc::parse_imperial_inches("14 7 3/8", inches));
    CHECK(std::fabs(inches - (14.0 * 12.0 + 7.375)) < 1e-6);
    CHECK(hb::calc::parse_imperial_inches("14 7", inches));
    CHECK(std::fabs(inches - (14.0 * 12.0 + 7.0)) < 1e-6);
    CHECK(hb::calc::parse_imperial_inches("7 3/8", inches));
    CHECK(std::fabs(inches - 7.375) < 1e-6);
    CHECK(hb::calc::parse_imperial_inches("14.7.3/8", inches));
    CHECK(std::fabs(inches - (14.0 * 12.0 + 7.375)) < 1e-6);

    // 1/64" precision + visible rounding delta
    const auto d16 = hb::calc::format_feet_inches_detailed(12.0 + 1.0 / 3.0, 16);
    CHECK(std::fabs(d16.delta_inches) > 0.01);
    const auto d64 = hb::calc::format_feet_inches_detailed(12.0 + 1.0 / 64.0, 64);
    CHECK(d64.text == "1'-0 1/64\"");
    CHECK(std::fabs(d64.delta_inches) < 1e-6);

    const auto conc = hb::calc::calc_concrete(20.0, 20.0, 4.0, 10.0);
    CHECK(std::fabs(conc.cubic_yards - (400.0 / 3.0 / 27.0)) < 0.05);
    CHECK(conc.bags_80lb > 200);

    // Sonotube concrete (12" dia x 4' deep x 6 piers)
    const auto tube = hb::calc::calc_sonotube_concrete(12.0, 4.0, 6, 10.0);
    CHECK(std::fabs(tube.cubic_feet - 18.8495) < 0.05);
    CHECK(tube.bags_80lb >= 34);

    // Lumber board feet (10 boards of 2x6x12 = 120 BF)
    CHECK(std::fabs(hb::calc::calc_board_feet(2.0, 6.0, 12.0, 10) - 120.0) < 1e-6);

    const auto st = hb::calc::calc_stairs(108.0, 10.5);
    CHECK(st.risers == 15);
    CHECK(st.code_ok);

    const auto sl = hb::calc::calc_slope(4.0, 12.0);
    CHECK(std::fabs(sl.angle_deg - 18.43) < 0.05);
    CHECK(std::fabs(sl.grade_pct - 33.33) < 0.1);

    std::cout << "All hb_calc_tests passed.\n";
    return 0;
}
