#pragma once

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace poly_us {

struct PriceLevel {
    double price = 0.0;
    double qty = 0.0;
};

enum class AssetMarketType {
    None,
    UpDown,
    AboveBelow,
    Range,
    OneTouch
};

enum class RangeKind {
    None,
    Below,
    Interior,
    Above
};

enum class ProductGroupStructure {
    Unknown,
    ExclusiveGroup,
    DirectionalGroup,
    SingleOrIndependent
};

enum class ExchangeVenue {
    PolymarketUS,
    Kalshi
};

enum class SportsLadderKind {
    None,
    SpreadMargin,
    TotalScore
};

enum class CanonicalMarketKind {
    None,
    GameMoneyline,
    GameSpread,
    GameTotal
};

struct CanonicalContractKey {
    CanonicalMarketKind kind = CanonicalMarketKind::None;
    std::string sport;         // "nfl", "nba", "nhl", "cfb", "cbb"
    std::string date_yyyymmdd; // "20261117"
    std::string matchup_key;   // alphabetically sorted team pair, e.g. "bal_lac"
    std::string target_team;   // winning team code for Moneyline / Spread
    int line_tenths = 0;       // e.g. 35 for 3.5 spread or 475 for 47.5 total

    std::string to_string() const {
        if (kind == CanonicalMarketKind::None) return "";
        std::string k = sport + ":" + date_yyyymmdd + ":" + matchup_key + ":";
        if (kind == CanonicalMarketKind::GameMoneyline) {
            return k + "ML:" + target_team;
        } else if (kind == CanonicalMarketKind::GameSpread) {
            return k + "SPREAD:" + target_team + ":" + std::to_string(line_tenths);
        } else {
            return k + "TOTAL:" + std::to_string(line_tenths);
        }
    }
};

struct SportsLadderTerms {
    SportsLadderKind kind = SportsLadderKind::None;
    std::string ladder_group_key;
    double threshold = 0.0;
};

struct AssetPriceTerms {
    AssetMarketType market_type = AssetMarketType::None;
    std::string asset_symbol;
    std::string window_end;
    std::optional<double> strike;
    std::optional<double> range_lower;
    std::optional<double> range_upper;
    RangeKind range_kind = RangeKind::None;
};

// Portable UTC ISO-8601 parser (`YYYY-MM-DDTHH:MM:SSZ` or `YYYY-MM-DD`) returning Unix epoch seconds
inline std::optional<std::int64_t> parse_iso8601_utc_seconds(const std::string& iso) {
    if (iso.size() < 10) return std::nullopt;
    try {
        const int y = std::stoi(iso.substr(0, 4));
        const int m = std::stoi(iso.substr(5, 2));
        const int d = std::stoi(iso.substr(8, 2));
        int hh = 23, mm = 59, ss = 59;
        if (iso.size() >= 19 && (iso[10] == 'T' || iso[10] == ' ')) {
            hh = std::stoi(iso.substr(11, 2));
            mm = std::stoi(iso.substr(14, 2));
            ss = std::stoi(iso.substr(17, 2));
        }

        // Howard Hinnant's civil-from-days inverse (days since 1970-01-01)
        const int yr = y - (m <= 2);
        const int era = (yr >= 0 ? yr : yr - 399) / 400;
        const unsigned yoe = static_cast<unsigned>(yr - era * 400);
        const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + static_cast<unsigned>(d) - 1;
        const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
        const std::int64_t days = static_cast<std::int64_t>(era) * 146097 +
                                  static_cast<std::int64_t>(doe) - 719468;

        return days * 86400LL + static_cast<std::int64_t>(hh) * 3600LL +
               static_cast<std::int64_t>(mm) * 60LL + static_cast<std::int64_t>(ss);
    } catch (...) {
        return std::nullopt;
    }
}

struct MarketBook {
    std::string market_slug;
    std::string event_slug;
    std::string product_prefix;
    std::string question;
    std::string state = "MARKET_STATE_OPEN";
    std::string transact_time;
    std::string end_date; // ISO-8601 settlement timestamp (`assetPriceTerms.windowEnd` or `endDate`)

    double tick_size = 0.01;
    double min_trade_qty = 1.0;

    std::string sports_market_type;
    std::string long_participant_id;
    std::optional<double> explicit_line;

    ExchangeVenue venue = ExchangeVenue::PolymarketUS;
    ProductGroupStructure group_structure = ProductGroupStructure::Unknown;
    std::optional<int> directional_date_yyyymmdd;
    std::string slug_game_date_iso; // Extracted `YYYY-MM-DDT23:59:59Z` from sports/event slug when present
    SportsLadderTerms sports_ladder;
    CanonicalContractKey canonical_key;

    std::vector<PriceLevel> bids;
    std::vector<PriceLevel> offers;

    AssetPriceTerms asset_terms;

    bool is_open() const {
        return state == "MARKET_STATE_OPEN";
    }

    // Returns days remaining until settlement (`windowEnd` preferred over `end_date`),
    // clamped at >= 0.01 days if in the future, or `fallback_days` if timestamp is missing.
    double days_to_expiry(double fallback_days = 30.0) const {
        const std::string& ts = !asset_terms.window_end.empty()
                                    ? asset_terms.window_end
                                    : (!slug_game_date_iso.empty() ? slug_game_date_iso : end_date);
        auto target_sec = parse_iso8601_utc_seconds(ts);
        if (!target_sec) return fallback_days;

        const auto now_sec = std::chrono::duration_cast<std::chrono::seconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
        const double diff_days = static_cast<double>(*target_sec - now_sec) / 86400.0;
        return std::max(0.01, diff_days);
    }

    static std::vector<std::string> split_hyphen(const std::string& s) {
        std::vector<std::string> parts;
        std::size_t start = 0;
        while (start < s.size()) {
            auto pos = s.find('-', start);
            if (pos == std::string::npos) {
                parts.push_back(s.substr(start));
                break;
            }
            parts.push_back(s.substr(start, pos - start));
            start = pos + 1;
        }
        return parts;
    }

    static std::optional<double> parse_pt_token(const std::string& tok) {
        if (tok.empty()) return std::nullopt;
        std::string normalized = tok;
        auto pt_pos = normalized.find("pt");
        if (pt_pos != std::string::npos) {
            normalized.replace(pt_pos, 2, ".");
        }
        try {
            std::size_t idx = 0;
            double v = std::stod(normalized, &idx);
            if (idx == normalized.size()) return v;
        } catch (...) {}
        return std::nullopt;
    }

    void infer_product_structure() {
        const auto parts = split_hyphen(market_slug);
        if (!parts.empty()) {
            product_prefix = parts[0];
        }

        if (product_prefix == "atc" || product_prefix == "tec" ||
            product_prefix == "tac" || product_prefix == "ewc") {
            group_structure = ProductGroupStructure::ExclusiveGroup;
        } else if (product_prefix == "prdc" || product_prefix == "asc" ||
                   product_prefix == "tsc") {
            group_structure = ProductGroupStructure::DirectionalGroup;
        } else if (product_prefix == "aec" || product_prefix == "cpausp" ||
                   product_prefix == "cpagsp") {
            group_structure = ProductGroupStructure::SingleOrIndependent;
        }

        if (asset_terms.market_type == AssetMarketType::Range) {
            group_structure = ProductGroupStructure::ExclusiveGroup;
        } else if (asset_terms.market_type == AssetMarketType::AboveBelow) {
            group_structure = ProductGroupStructure::DirectionalGroup;
        }

        if (product_prefix == "prdc") {
            directional_date_yyyymmdd = parse_trailing_date_yyyymmdd(parts);
        } else if (product_prefix == "asc" || product_prefix == "tsc") {
            parse_sports_ladder_terms(parts);
        }
        infer_canonical_sports_key(parts);
    }

    static std::string normalize_team_code(std::string t) {
        std::transform(t.begin(), t.end(), t.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (t == "jac") return "jax";
        if (t == "was") return "wsh";
        if (t == "la") return "lar";
        if (t == "gs") return "gsw";
        if (t == "ny") return "nyk";
        if (t == "no") return "nop";
        if (t == "sa") return "sas";
        if (t == "utah") return "uta";
        if (t == "sj") return "sjs";
        if (t == "tb") return "tbl";
        if (t == "nj") return "njd";
        return t;
    }

    void infer_canonical_sports_key(const std::vector<std::string>& parts) {
        // Extract embedded YYYY-MM-DD game date from slug if present so `days_to_expiry()` uses actual
        // game date instead of Polymarket US's 14-day post-game settlement buffer.
        std::size_t date_idx = 0;
        for (std::size_t i = 1; i + 2 < parts.size(); ++i) {
            if (parts[i].size() == 4 && parts[i + 1].size() == 2 && parts[i + 2].size() == 2 &&
                std::isdigit(static_cast<unsigned char>(parts[i][0])) &&
                std::isdigit(static_cast<unsigned char>(parts[i + 1][0])) &&
                std::isdigit(static_cast<unsigned char>(parts[i + 2][0]))) {
                try {
                    int y = std::stoi(parts[i]);
                    int m = std::stoi(parts[i + 1]);
                    int d = std::stoi(parts[i + 2]);
                    if (y >= 2020 && y <= 2100 && m >= 1 && m <= 12 && d >= 1 && d <= 31) {
                        date_idx = i;
                        slug_game_date_iso = parts[i] + "-" + parts[i + 1] + "-" + parts[i + 2] + "T23:59:59Z";
                        break;
                    }
                } catch (...) {}
            }
        }

        if (venue != ExchangeVenue::PolymarketUS) return;
        // Polymarket US sports slugs:
        //   aec-nfl-buf-nyj-2026-11-16 (binary moneyline, or with -buf suffix)
        //   asc-nfl-kc-phi-2026-02-09-neg-3pt5
        //   tsc-nfl-ne-den-2026-01-25-44-5
        if (parts.size() < 7 || date_idx < 4) return;
        const std::string& sport = parts[1];
        if (sport != "nfl" && sport != "nba" && sport != "nhl" && sport != "cfb" && sport != "cbb") {
            return;
        }
        const std::string t1 = normalize_team_code(parts[date_idx - 2]);
        const std::string t2 = normalize_team_code(parts[date_idx - 1]);
        const std::string yyyymmdd = parts[date_idx] + parts[date_idx + 1] + parts[date_idx + 2];
        const std::string matchup = (t1 < t2) ? (t1 + "_" + t2) : (t2 + "_" + t1);

        // Guard against matching quarter/half/period sub-markets (`q1`..`q4`, `fh`, `sh`, `p1`..`p3`, `h1`, `h2`)
        // against Kalshi full-game contracts (`KXNBAGAME`, `KXNBASPREAD`, `KXNBATOTAL`).
        for (std::size_t k = date_idx + 3; k < parts.size(); ++k) {
            const std::string& tok = parts[k];
            if (tok == "fh" || tok == "sh" || tok == "h1" || tok == "h2" ||
                tok == "q1" || tok == "q2" || tok == "q3" || tok == "q4" ||
                tok == "p1" || tok == "p2" || tok == "p3" || tok == "ot") {
                return;
            }
        }
        if (sports_market_type.find("quarter") != std::string::npos ||
            sports_market_type.find("half") != std::string::npos ||
            sports_market_type.find("period") != std::string::npos) {
            return;
        }

        if (sports_ladder.kind == SportsLadderKind::TotalScore && sports_ladder.threshold > 0.0) {
            canonical_key.kind = CanonicalMarketKind::GameTotal;
            canonical_key.sport = sport;
            canonical_key.date_yyyymmdd = yyyymmdd;
            canonical_key.matchup_key = matchup;
            canonical_key.line_tenths = static_cast<int>(std::llround(sports_ladder.threshold * 10.0));
        } else if (sports_ladder.kind == SportsLadderKind::SpreadMargin && sports_ladder.threshold > 0.0) {
            // Only match full-game `neg` (win by > X.5) against Kalshi KX*SPREAD (which also settles on winning by > X.5)
            if (market_slug.find("-neg-") != std::string::npos) {
                std::string fav_team = !long_participant_id.empty()
                                           ? normalize_team_code(long_participant_id)
                                           : t1;
                canonical_key.kind = CanonicalMarketKind::GameSpread;
                canonical_key.sport = sport;
                canonical_key.date_yyyymmdd = yyyymmdd;
                canonical_key.matchup_key = matchup;
                canonical_key.target_team = fav_team;
                canonical_key.line_tenths = static_cast<int>(std::llround(sports_ladder.threshold * 10.0));
            }
        } else if (product_prefix == "aec" || product_prefix == "atc" || product_prefix == "tac") {
            std::string win_team;
            if (date_idx + 3 == parts.size() - 1) {
                win_team = normalize_team_code(parts.back());
            } else if (date_idx + 2 == parts.size() - 1) {
                win_team = !long_participant_id.empty() ? normalize_team_code(long_participant_id) : t1;
            }
            if (win_team == t1 || win_team == t2) {
                canonical_key.kind = CanonicalMarketKind::GameMoneyline;
                canonical_key.sport = sport;
                canonical_key.date_yyyymmdd = yyyymmdd;
                canonical_key.matchup_key = matchup;
                canonical_key.target_team = win_team;
            }
        }
    }

    static std::optional<int> parse_trailing_date_yyyymmdd(const std::vector<std::string>& parts) {
        if (parts.size() < 4) return std::nullopt;
        const std::string& p1 = parts[parts.size() - 3];
        const std::string& p2 = parts[parts.size() - 2];
        const std::string& p3 = parts[parts.size() - 1];
        try {
            int a = std::stoi(p1);
            int b = std::stoi(p2);
            int c = std::stoi(p3);
            if (c >= 2020 && c <= 2100 && a >= 1 && a <= 12 && b >= 1 && b <= 31) {
                return c * 10000 + a * 100 + b;
            }
            if (a >= 2020 && a <= 2100 && b >= 1 && b <= 12 && c >= 1 && c <= 31) {
                return a * 10000 + b * 100 + c;
            }
        } catch (...) {
            return std::nullopt;
        }
        return std::nullopt;
    }

    void parse_sports_ladder_terms(const std::vector<std::string>& parts) {
        sports_ladder = SportsLadderTerms{};
        if (parts.size() < 6) return;

        std::size_t date_end_idx = 0;
        for (std::size_t i = 1; i + 2 < parts.size(); ++i) {
            if (parts[i].size() == 4 && parts[i + 1].size() == 2 && parts[i + 2].size() == 2) {
                try {
                    int y = std::stoi(parts[i]);
                    int m = std::stoi(parts[i + 1]);
                    int d = std::stoi(parts[i + 2]);
                    if (y >= 2020 && y <= 2100 && m >= 1 && m <= 12 && d >= 1 && d <= 31) {
                        date_end_idx = i + 2;
                        break;
                    }
                } catch (...) {}
            }
        }
        if (date_end_idx == 0 || date_end_idx + 1 >= parts.size()) return;

        std::string base_event_id;
        for (std::size_t i = 1; i <= date_end_idx; ++i) {
            if (!base_event_id.empty()) base_event_id.push_back('-');
            base_event_id += parts[i];
        }
        if (event_slug.empty()) event_slug = base_event_id;

        if (product_prefix == "tsc") {
            std::optional<double> line_val = explicit_line;
            std::size_t qualifier_end = parts.size();

            if (!line_val) {
                if (auto v1 = parse_pt_token(parts.back())) {
                    if (date_end_idx + 2 <= parts.size() - 1 &&
                        parts.back().find("pt") == std::string::npos &&
                        parts.back().size() == 1 && std::isdigit(static_cast<unsigned char>(parts.back()[0]))) {
                        if (auto v_int = parse_pt_token(parts[parts.size() - 2])) {
                            line_val = *v_int + (*v1 / 10.0);
                            qualifier_end = parts.size() - 2;
                        }
                    }
                    if (!line_val) {
                        line_val = *v1;
                        qualifier_end = parts.size() - 1;
                    }
                }
            }

            if (line_val && *line_val > 0.0) {
                std::string sub_qualifier = sports_market_type;
                for (std::size_t k = date_end_idx + 1; k < qualifier_end; ++k) {
                    sub_qualifier += ":" + parts[k];
                }
                sports_ladder.kind = SportsLadderKind::TotalScore;
                sports_ladder.ladder_group_key = "tsc:" + base_event_id + ":" + sub_qualifier;
                sports_ladder.threshold = *line_val;
            }
        } else if (product_prefix == "asc") {
            std::string sign_token;
            std::string extra_qualifiers = sports_market_type + ":" + long_participant_id;
            std::size_t sign_idx = 0;

            for (std::size_t k = date_end_idx + 1; k < parts.size(); ++k) {
                if (parts[k] == "neg" || parts[k] == "pos") {
                    sign_token = parts[k];
                    sign_idx = k;
                    break;
                }
                extra_qualifiers += ":" + parts[k];
            }
            if (sign_token.empty() || sign_idx + 1 >= parts.size()) return;

            std::optional<double> spread_mag = explicit_line ? std::abs(*explicit_line) : std::optional<double>{};
            if (!spread_mag) {
                if (sign_idx + 2 == parts.size() - 1) {
                    auto v_int = parse_pt_token(parts[sign_idx + 1]);
                    auto v_dec = parse_pt_token(parts[sign_idx + 2]);
                    if (v_int && v_dec) spread_mag = *v_int + (*v_dec / 10.0);
                } else {
                    spread_mag = parse_pt_token(parts[sign_idx + 1]);
                }
            }

            if (spread_mag && *spread_mag > 0.0) {
                sports_ladder.kind = SportsLadderKind::SpreadMargin;
                sports_ladder.ladder_group_key =
                    "asc:" + base_event_id + ":" + extra_qualifiers + ":" + sign_token;
                // Store signed difficulty threshold so larger `threshold` ALWAYS means the HARDER outcome:
                // - For `neg` (-3.5 vs -6.5): +6.5 > +3.5 (-6.5 is harder and implies -3.5)
                // - For `pos` (+1.5 vs +3.5): -1.5 > -3.5 (+1.5 is harder and implies +3.5)
                sports_ladder.threshold = (sign_token == "pos") ? (1000.0 - *spread_mag) : *spread_mag;
            }
        }
    }

    void normalize() {
        infer_product_structure();
        std::sort(bids.begin(), bids.end(),
                  [](const PriceLevel& a, const PriceLevel& b) { return a.price > b.price; });
        std::sort(offers.begin(), offers.end(),
                  [](const PriceLevel& a, const PriceLevel& b) { return a.price < b.price; });
    }
};

struct SweepFill {
    double filled_qty = 0.0;
    double raw_notional_usd = 0.0;
    double taker_fee_usd = 0.0;
    double total_cost_usd = 0.0;
    double vwap_price = 0.0;
    double worst_limit_px = 0.0;
};

class FeeSchedule {
public:
    explicit FeeSchedule(double theta_taker = 0.0695,
                         double theta_maker_rebate = 0.0035,
                         bool round_up_cents = false)
        : theta_taker_(theta_taker),
          theta_maker_rebate_(theta_maker_rebate),
          round_up_cents_(round_up_cents) {}

    static double ceil_round_cents(double usd_amount) {
        return std::ceil((usd_amount * 100.0) - 1e-9) / 100.0;
    }

    static double bankers_round_cents(double usd_amount) {
        const double cents = usd_amount * 100.0;
        const double floored = std::floor(cents);
        const double diff = cents - floored;
        constexpr double eps = 1e-9;

        double rounded_cents = 0.0;
        if (diff > 0.5 + eps) {
            rounded_cents = floored + 1.0;
        } else if (diff < 0.5 - eps) {
            rounded_cents = floored;
        } else {
            const auto as_int = static_cast<std::int64_t>(floored);
            rounded_cents = (as_int % 2 == 0) ? floored : (floored + 1.0);
        }
        return rounded_cents / 100.0;
    }

    double taker_fee(double contracts, double price) const {
        if (contracts <= 0.0 || price <= 0.0 || price >= 1.0 || theta_taker_ <= 0.0) {
            return 0.0;
        }
        const double raw_fee = theta_taker_ * contracts * price * (1.0 - price);
        return round_up_cents_ ? ceil_round_cents(raw_fee) : bankers_round_cents(raw_fee);
    }

    double maker_rebate(double contracts, double price) const {
        if (contracts <= 0.0 || price <= 0.0 || price >= 1.0 || theta_maker_rebate_ <= 0.0) {
            return 0.0;
        }
        const double raw_rebate = theta_maker_rebate_ * contracts * price * (1.0 - price);
        return bankers_round_cents(raw_rebate);
    }

    double theta_taker() const { return theta_taker_; }

private:
    double theta_taker_;
    double theta_maker_rebate_;
    bool round_up_cents_ = false;
};

inline std::optional<SweepFill> sweep_buy_yes(const MarketBook& book,
                                              double target_qty,
                                              const FeeSchedule& fees) {
    if (!book.is_open() || target_qty < book.min_trade_qty || book.offers.empty()) {
        return std::nullopt;
    }

    double remaining = target_qty;
    double raw_notional = 0.0;
    double total_fee = 0.0;
    double worst_px = 0.0;

    for (const auto& lvl : book.offers) {
        if (lvl.qty <= 0.0 || lvl.price <= 0.0 || lvl.price >= 1.0) continue;
        const double take = std::min(remaining, lvl.qty);
        raw_notional += take * lvl.price;
        total_fee += fees.taker_fee(take, lvl.price);
        worst_px = lvl.price;
        remaining -= take;
        if (remaining <= 1e-9) {
            return SweepFill{
                target_qty,
                raw_notional,
                total_fee,
                raw_notional + total_fee,
                raw_notional / target_qty,
                worst_px
            };
        }
    }
    return std::nullopt;
}

inline std::optional<SweepFill> sweep_buy_no(const MarketBook& book,
                                             double target_qty,
                                             const FeeSchedule& fees) {
    if (!book.is_open() || target_qty < book.min_trade_qty || book.bids.empty()) {
        return std::nullopt;
    }

    double remaining = target_qty;
    double raw_no_notional = 0.0;
    double total_fee = 0.0;
    double worst_no_px = 0.0;

    for (const auto& lvl : book.bids) {
        if (lvl.qty <= 0.0 || lvl.price <= 0.0 || lvl.price >= 1.0) continue;
        const double take = std::min(remaining, lvl.qty);
        const double no_price = 1.0 - lvl.price;
        raw_no_notional += take * no_price;
        total_fee += fees.taker_fee(take, no_price);
        worst_no_px = no_price;
        remaining -= take;
        if (remaining <= 1e-9) {
            return SweepFill{
                target_qty,
                raw_no_notional,
                total_fee,
                raw_no_notional + total_fee,
                raw_no_notional / target_qty,
                worst_no_px
            };
        }
    }
    return std::nullopt;
}

} // namespace poly_us