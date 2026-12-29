#include "hb/calc/calc.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <string>
#include <vector>

namespace hb::calc {
namespace {

std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

std::vector<std::string_view> split_ws(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t pos = 0;
    while (pos < s.size()) {
        while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) ++pos;
        if (pos >= s.size()) break;
        std::size_t end = pos;
        while (end < s.size() && !std::isspace(static_cast<unsigned char>(s[end]))) ++end;
        out.push_back(s.substr(pos, end - pos));
        pos = end;
    }
    return out;
}

std::vector<std::string_view> split_char(std::string_view s, char delim) {
    std::vector<std::string_view> out;
    std::size_t pos = 0;
    while (pos <= s.size()) {
        const std::size_t next = s.find(delim, pos);
        if (next == std::string_view::npos) {
            out.push_back(s.substr(pos));
            break;
        }
        out.push_back(s.substr(pos, next - pos));
        pos = next + 1;
    }
    return out;
}

double parse_single_num_or_frac(std::string_view part, bool& ok) {
    part = trim(part);
    if (part.empty()) { ok = false; return 0.0; }
    const std::size_t slash = part.find('/');
    try {
        if (slash != std::string_view::npos) {
            const double num = std::stod(std::string(part.substr(0, slash)));
            const double den = std::stod(std::string(part.substr(slash + 1)));
            if (den == 0.0) { ok = false; return 0.0; }
            ok = true;
            return num / den;
        }
        ok = true;
        return std::stod(std::string(part));
    } catch (...) {
        ok = false;
        return 0.0;
    }
}

double parse_number_or_frac(std::string_view s, bool& ok) {
    s = trim(s);
    if (s.empty()) { ok = false; return 0.0; }
    double total = 0.0;
    for (std::string_view part : split_ws(s)) {
        bool pok = false;
        total += parse_single_num_or_frac(part, pok);
        if (!pok) { ok = false; return 0.0; }
    }
    ok = true;
    return total;
}

bool is_whole_digits(std::string_view s) {
    if (s.empty()) return false;
    for (char ch : s) if (!std::isdigit(static_cast<unsigned char>(ch))) return false;
    return true;
}

} // namespace

bool parse_imperial_inches(std::string_view token, double& out_inches) {
    token = trim(token);
    if (token.empty()) return false;

    double sign = 1.0;
    if (token.front() == '-') { sign = -1.0; token.remove_prefix(1); }
    else if (token.front() == '+') { token.remove_prefix(1); }
    token = trim(token);

    const std::size_t ft_pos = token.find('\'');
    if (ft_pos != std::string_view::npos) {
        bool ok_ft = false;
        const double feet = parse_number_or_frac(token.substr(0, ft_pos), ok_ft);
        if (!ok_ft) return false;
        std::string_view rest = trim(token.substr(ft_pos + 1));
        if (!rest.empty() && rest.front() == '-') rest.remove_prefix(1);
        rest = trim(rest);
        if (!rest.empty() && rest.back() == '"') rest.remove_suffix(1);
        double inches = 0.0;
        if (!trim(rest).empty()) {
            bool ok_in = false;
            inches = parse_number_or_frac(rest, ok_in);
            if (!ok_in) return false;
        }
        out_inches = sign * (feet * 12.0 + inches);
        return true;
    }

    if (!token.empty() && token.back() == '"') {
        token.remove_suffix(1);
        bool ok = false;
        const double val = parse_number_or_frac(token, ok);
        if (!ok) return false;
        out_inches = sign * val;
        return true;
    }

    // Dot shorthand: "14.7.3/8" -> 14 ft 7-3/8 in
    const auto dot_parts = split_char(token, '.');
    if (dot_parts.size() == 3) {
        bool ok0 = false, ok1 = false, ok2 = false;
        const double ft = parse_single_num_or_frac(dot_parts[0], ok0);
        const double in = parse_single_num_or_frac(dot_parts[1], ok1);
        const double fr = parse_single_num_or_frac(dot_parts[2], ok2);
        if (ok0 && ok1 && ok2) {
            out_inches = sign * (ft * 12.0 + in + fr);
            return true;
        }
    }

    // Space shorthand:
    //   "14 7 3/8" -> 14 ft 7-3/8 in (3 tokens, 3rd is fraction)
    //   "14 7"     -> 14 ft 7 in     (2 whole-integer tokens, no fraction)
    //   "7 3/8"    -> 7-3/8 in       (2 tokens, 2nd is fraction)
    const auto ws_parts = split_ws(token);
    if (ws_parts.size() == 3 && ws_parts[2].find('/') != std::string_view::npos) {
        bool ok0 = false, ok1 = false, ok2 = false;
        const double ft = parse_single_num_or_frac(ws_parts[0], ok0);
        const double in = parse_single_num_or_frac(ws_parts[1], ok1);
        const double fr = parse_single_num_or_frac(ws_parts[2], ok2);
        if (ok0 && ok1 && ok2) {
            out_inches = sign * (ft * 12.0 + in + fr);
            return true;
        }
    }
    if (ws_parts.size() == 2 && is_whole_digits(ws_parts[0]) && is_whole_digits(ws_parts[1])) {
        bool ok0 = false, ok1 = false;
        const double ft = parse_single_num_or_frac(ws_parts[0], ok0);
        const double in = parse_single_num_or_frac(ws_parts[1], ok1);
        if (ok0 && ok1) {
            out_inches = sign * (ft * 12.0 + in);
            return true;
        }
    }

    bool ok = false;
    const double val = parse_number_or_frac(token, ok);
    if (!ok) return false;
    out_inches = sign * val;
    return true;
}

FormattedImperial format_feet_inches_detailed(double total_inches, int denom) {
    if (denom <= 0) denom = 16;
    const bool neg = total_inches < 0.0;
    const double abs_in = std::fabs(total_inches);
    const long long total_ticks = static_cast<long long>(std::llround(abs_in * static_cast<double>(denom)));
    const double rounded_in = (neg ? -1.0 : 1.0) * (static_cast<double>(total_ticks) / static_cast<double>(denom));

    const long long ft_ticks = 12LL * denom;
    const long long feet = total_ticks / ft_ticks;
    const long long rem_ticks = total_ticks % ft_ticks;
    const long long whole_in = rem_ticks / denom;
    long long frac_num = rem_ticks % denom;
    long long frac_den = denom;

    if (frac_num > 0) {
        const long long g = std::gcd(frac_num, frac_den);
        frac_num /= g;
        frac_den /= g;
    }

    char buf[96];
    if (frac_num > 0) {
        std::snprintf(buf, sizeof(buf), "%s%lld'-%lld %lld/%lld\"", neg ? "-" : "", feet, whole_in, frac_num, frac_den);
    } else {
        std::snprintf(buf, sizeof(buf), "%s%lld'-%lld\"", neg ? "-" : "", feet, whole_in);
    }
    return FormattedImperial{std::string(buf), rounded_in, rounded_in - total_inches};
}

std::string format_feet_inches(double total_inches, int denom) {
    return format_feet_inches_detailed(total_inches, denom).text;
}

bool eval_imperial_expr(std::string_view expr, double& out_inches, std::string* error_out) {
    struct Tok { bool is_op; char op; double val; };
    std::vector<Tok> toks;
    std::size_t i = 0;

    while (i < expr.size()) {
        while (i < expr.size() && std::isspace(static_cast<unsigned char>(expr[i]))) ++i;
        if (i >= expr.size()) break;

        const char ch = expr[i];
        if ((ch == '+' || ch == '-' || ch == '*' || ch == '/') && !toks.empty() && !toks.back().is_op) {
            toks.push_back(Tok{true, ch, 0.0});
            ++i;
            continue;
        }

        const std::size_t start = i;
        while (i < expr.size()) {
            const char c = expr[i];
            if (c == '+' || c == '*' || c == '/') {
                if (c == '/' && i > start && i + 1 < expr.size() &&
                    std::isdigit(static_cast<unsigned char>(expr[i - 1])) &&
                    std::isdigit(static_cast<unsigned char>(expr[i + 1]))) {
                    ++i;
                    continue;
                }
                break;
            }
            if (c == '-') {
                if (i > start && expr[i - 1] == '\'') { ++i; continue; }
                if (i > start) break;
            }
            ++i;
        }
        double val = 0.0;
        if (!parse_imperial_inches(expr.substr(start, i - start), val)) {
            if (error_out) *error_out = "Could not parse: " + std::string(expr.substr(start, i - start));
            return false;
        }
        toks.push_back(Tok{false, 0, val});
    }

    if (toks.empty() || toks.back().is_op) {
        if (error_out) *error_out = "Incomplete expression.";
        return false;
    }

    std::vector<Tok> pass;
    for (std::size_t k = 0; k < toks.size(); ++k) {
        if (toks[k].is_op && (toks[k].op == '*' || toks[k].op == '/')) {
            const double lhs = pass.back().val;
            const double rhs = toks[++k].val;
            if (toks[k - 1].op == '/' && rhs == 0.0) {
                if (error_out) *error_out = "Division by zero.";
                return false;
            }
            pass.back().val = (toks[k - 1].op == '*') ? (lhs * rhs) : (lhs / rhs);
        } else {
            pass.push_back(toks[k]);
        }
    }

    double acc = pass[0].val;
    for (std::size_t k = 1; k + 1 < pass.size(); k += 2) {
        if (pass[k].op == '+') acc += pass[k + 1].val;
        else acc -= pass[k + 1].val;
    }
    out_inches = acc;
    return true;
}

ConcreteResult calc_concrete(double len_ft, double wid_ft, double depth_in, double waste_pct) {
    ConcreteResult r{};
    if (len_ft <= 0 || wid_ft <= 0 || depth_in <= 0) return r;
    r.cubic_feet = len_ft * wid_ft * (depth_in / 12.0);
    r.cubic_yards = r.cubic_feet / 27.0;
    const double mult = 1.0 + std::max(0.0, waste_pct) / 100.0;
    r.cubic_yards_with_waste = r.cubic_yards * mult;
    const double cf_waste = r.cubic_feet * mult;
    r.bags_80lb = static_cast<int>(std::ceil(cf_waste / 0.60));
    r.bags_60lb = static_cast<int>(std::ceil(cf_waste / 0.45));
    return r;
}

ConcreteResult calc_sonotube_concrete(double diameter_in, double depth_ft, int count, double waste_pct) {
    ConcreteResult r{};
    if (diameter_in <= 0 || depth_ft <= 0 || count <= 0) return r;
    constexpr double kPi = 3.14159265358979323846;
    const double rad_ft = (diameter_in / 12.0) * 0.5;
    r.cubic_feet = kPi * rad_ft * rad_ft * depth_ft * static_cast<double>(count);
    r.cubic_yards = r.cubic_feet / 27.0;
    const double mult = 1.0 + std::max(0.0, waste_pct) / 100.0;
    r.cubic_yards_with_waste = r.cubic_yards * mult;
    const double cf_waste = r.cubic_feet * mult;
    r.bags_80lb = static_cast<int>(std::ceil(cf_waste / 0.60));
    r.bags_60lb = static_cast<int>(std::ceil(cf_waste / 0.45));
    return r;
}

double calc_board_feet(double thick_in, double width_in, double len_ft, int qty) {
    if (thick_in <= 0 || width_in <= 0 || len_ft <= 0 || qty <= 0) return 0.0;
    return (thick_in * width_in * len_ft / 12.0) * static_cast<double>(qty);
}

StairResult calc_stairs(double total_rise_in, double tread_in) {
    StairResult r{};
    if (total_rise_in <= 0 || tread_in <= 0) return r;
    r.risers = std::max(1, static_cast<int>(std::round(total_rise_in / 7.25)));
    r.riser_in = total_rise_in / static_cast<double>(r.risers);
    r.treads = std::max(0, r.risers - 1);
    r.total_run_in = static_cast<double>(r.treads) * tread_in;
    r.stringer_in = std::hypot(total_rise_in, r.total_run_in);
    r.code_ok = (r.riser_in >= 4.0 && r.riser_in <= 7.75 && tread_in >= 10.0);
    return r;
}

SlopeResult calc_slope(double rise, double run) {
    SlopeResult r{};
    if (run <= 0) return r;
    constexpr double kRadToDeg = 57.29577951308232;
    r.pitch_per_12 = (rise / run) * 12.0;
    r.grade_pct = (rise / run) * 100.0;
    r.angle_deg = std::atan(rise / run) * kRadToDeg;
    r.rafter_len = std::hypot(rise, run);
    return r;
}

} // namespace hb::calc
