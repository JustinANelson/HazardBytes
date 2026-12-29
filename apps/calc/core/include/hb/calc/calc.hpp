#pragma once

#include <string>
#include <string_view>

namespace hb::calc {

struct FormattedImperial {
    std::string text;
    double rounded_inches = 0.0;
    double delta_inches = 0.0; // rounded_inches - raw_inches
};

bool parse_imperial_inches(std::string_view token, double& out_inches);
std::string format_feet_inches(double total_inches, int denom = 16);
FormattedImperial format_feet_inches_detailed(double total_inches, int denom = 16);
bool eval_imperial_expr(std::string_view expr, double& out_inches, std::string* error_out = nullptr);

struct ConcreteResult {
    double cubic_feet = 0.0;
    double cubic_yards = 0.0;
    double cubic_yards_with_waste = 0.0;
    int bags_80lb = 0;
    int bags_60lb = 0;
};
ConcreteResult calc_concrete(double len_ft, double wid_ft, double depth_in, double waste_pct = 10.0);
ConcreteResult calc_sonotube_concrete(double diameter_in, double depth_ft, int count = 1, double waste_pct = 10.0);

double calc_board_feet(double thick_in, double width_in, double len_ft, int qty = 1);

struct StairResult {
    int risers = 0;
    int treads = 0;
    double riser_in = 0.0;
    double total_run_in = 0.0;
    double stringer_in = 0.0;
    bool code_ok = false;
};
StairResult calc_stairs(double total_rise_in, double tread_in = 10.5);

struct SlopeResult {
    double pitch_per_12 = 0.0;
    double angle_deg = 0.0;
    double grade_pct = 0.0;
    double rafter_len = 0.0;
};
SlopeResult calc_slope(double rise, double run);

} // namespace hb::calc
