#pragma once

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "orderbook.hpp"

namespace poly_us {

enum class ArbKind {
    EventYesBasket,
    EventNoBasket,
    RangePartitionBasket,
    StrikeMonotonicity,
    DateLadderImplication,
    SpreadLadderMonotonicity,
    TotalLadderMonotonicity,
    CrossVenueSportsArb
};

enum class LegSide {
    BuyYes,
    BuyNo
};

struct ArbLegInstruction {
    std::string market_slug;
    LegSide side;
    double qty = 0.0;
    double limit_px = 0.0;
    double expected_vwap = 0.0;
    double expected_fee_usd = 0.0;
    double expected_cost_usd = 0.0;
};

struct MakerLeadQuote {
    ArbKind kind;
    std::string group_id;
    std::string lead_market_slug;
    LegSide lead_side;
    double lot_qty = 0.0;
    double maker_bid_px = 0.0;
    double current_best_bid = 0.0;
    double current_best_offer = 0.0;
    double maker_rebate_usd = 0.0;
    double hedge_legs_taker_cost_usd = 0.0;
    double projected_locked_profit_usd = 0.0;
    double days_to_expiry = 0.0;
    double annualized_apy_pct = 0.0;
};

struct ArbOpportunity {
    ArbKind kind;
    std::string group_id;
    double optimal_qty = 0.0;
    double gross_cost_usd = 0.0;
    double total_fees_usd = 0.0;
    double total_cost_usd = 0.0;
    double guaranteed_payout_usd = 0.0;
    double locked_profit_usd = 0.0;
    double net_roi_pct = 0.0;
    double days_to_expiry = 0.0;
    double annualized_apy_pct = 0.0;
    std::vector<ArbLegInstruction> legs;
    std::optional<MakerLeadQuote> maker_lead_plan;
};

class PolymarketUSArbScanner {
public:
    explicit PolymarketUSArbScanner(FeeSchedule fee_schedule = FeeSchedule(0.0695, 0.0),
                                    double min_net_profit_usd = 0.10,
                                    double max_sets_per_arb = 500.0,
                                    double max_days_to_expiry = 14.0,
                                    double min_annualized_apy_pct = 20.0)
        : fees_(fee_schedule),
          min_net_profit_usd_(min_net_profit_usd),
          max_sets_per_arb_(max_sets_per_arb),
          max_days_to_expiry_(max_days_to_expiry),
          min_annualized_apy_pct_(min_annualized_apy_pct) {}

    static double compute_annualized_apy(double net_roi_pct, double days_to_expiry) {
        const double effective_days = std::max(days_to_expiry, 0.25); // Clamp at 6 hours for scaling stability
        return net_roi_pct * (365.0 / effective_days);
    }

    static double group_max_days_to_expiry(const std::vector<MarketBook>& books) {
        double max_days = 0.01;
        for (const auto& b : books) {
            max_days = std::max(max_days, b.days_to_expiry());
        }
        return max_days;
    }

    bool passes_capital_efficiency(double net_roi_pct, double days_to_expiry) const {
        if (days_to_expiry > max_days_to_expiry_) return false;
        if (compute_annualized_apy(net_roi_pct, days_to_expiry) < min_annualized_apy_pct_) return false;
        return true;
    }

    std::vector<ArbOpportunity> scan_multi_outcome_event(
        const std::string& event_slug,
        const std::vector<MarketBook>& outcomes) const {

        std::vector<ArbOpportunity> found;
        const std::size_t n = outcomes.size();
        if (n < 2 || n > 20) return found;

        std::vector<MarketBook> date_ladder_mkts;
        std::vector<MarketBook> sports_ladder_mkts;
        std::vector<MarketBook> exclusive_mkts;
        std::string common_prefix;

        for (const auto& m : outcomes) {
            if (!m.is_open()) continue;
            if (m.product_prefix == "prdc" && m.directional_date_yyyymmdd.has_value()) {
                date_ladder_mkts.push_back(m);
            } else if (m.sports_ladder.kind != SportsLadderKind::None) {
                sports_ladder_mkts.push_back(m);
            } else if (m.group_structure == ProductGroupStructure::ExclusiveGroup) {
                if (common_prefix.empty()) common_prefix = m.product_prefix;
                if (m.product_prefix == common_prefix) {
                    exclusive_mkts.push_back(m);
                }
            }
        }

        if (date_ladder_mkts.size() >= 2) {
            std::sort(date_ladder_mkts.begin(), date_ladder_mkts.end(),
                      [](const MarketBook& a, const MarketBook& b) {
                          return *a.directional_date_yyyymmdd < *b.directional_date_yyyymmdd;
                      });
            for (std::size_t i = 0; i < date_ladder_mkts.size(); ++i) {
                for (std::size_t j = i + 1; j < date_ladder_mkts.size(); ++j) {
                    if (*date_ladder_mkts[j].directional_date_yyyymmdd <=
                        *date_ladder_mkts[i].directional_date_yyyymmdd) {
                        continue;
                    }
                    if (auto imp_arb = evaluate_implication_pair(
                            ArbKind::DateLadderImplication, event_slug,
                            date_ladder_mkts[i], date_ladder_mkts[j])) {
                        found.push_back(*imp_arb);
                    }
                }
            }
        }

        if (sports_ladder_mkts.size() >= 2) {
            auto sp_arbs = scan_sports_directional_ladders(sports_ladder_mkts);
            found.insert(found.end(), sp_arbs.begin(), sp_arbs.end());
        }

        if (exclusive_mkts.size() != n || n < 2) return found;

        double sum_best_bids = 0.0;
        double sum_best_offers = 0.0;
        for (const auto& m : exclusive_mkts) {
            if (!m.bids.empty()) sum_best_bids += m.bids.front().price;
            if (!m.offers.empty()) sum_best_offers += m.offers.front().price;
        }
        if (sum_best_bids > 1.35) return found;

        const std::vector<double> candidate_lots = build_candidate_lots(exclusive_mkts);

        if (sum_best_offers >= 0.65) {
            if (auto yes_arb = optimize_basket(
                    ArbKind::EventYesBasket, event_slug, exclusive_mkts,
                    LegSide::BuyYes, 1.0, candidate_lots)) {
                found.push_back(*yes_arb);
            }
        }

        const double no_basket_payout_per_set = static_cast<double>(n - 1);
        if (auto no_arb = optimize_basket(
                ArbKind::EventNoBasket, event_slug, exclusive_mkts, LegSide::BuyNo,
                no_basket_payout_per_set, candidate_lots)) {
            found.push_back(*no_arb);
        }

        return found;
    }

    std::vector<ArbOpportunity> scan_sports_directional_ladders(
        const std::vector<MarketBook>& all_markets) const {

        std::vector<ArbOpportunity> results;
        std::map<std::string, std::vector<MarketBook>> ladders;

        for (const auto& m : all_markets) {
            if (!m.is_open()) continue;
            if (m.sports_ladder.kind == SportsLadderKind::None ||
                m.sports_ladder.ladder_group_key.empty() ||
                m.sports_ladder.threshold <= 0.0) {
                continue;
            }
            ladders[m.sports_ladder.ladder_group_key].push_back(m);
        }

        for (auto& [group_key, group] : ladders) {
            if (group.size() < 2) continue;

            std::sort(group.begin(), group.end(),
                      [](const MarketBook& a, const MarketBook& b) {
                          return a.sports_ladder.threshold < b.sports_ladder.threshold;
                      });

            for (std::size_t i = 0; i < group.size(); ++i) {
                for (std::size_t j = i + 1; j < group.size(); ++j) {
                    const auto& easier_low_mkt = group[i];
                    const auto& harder_high_mkt = group[j];
                    if (harder_high_mkt.sports_ladder.threshold <=
                        easier_low_mkt.sports_ladder.threshold + 1e-6) {
                        continue;
                    }

                    const ArbKind kind =
                        (harder_high_mkt.sports_ladder.kind == SportsLadderKind::SpreadMargin)
                            ? ArbKind::SpreadLadderMonotonicity
                            : ArbKind::TotalLadderMonotonicity;

                    if (auto arb = evaluate_implication_pair(
                            kind, group_key, harder_high_mkt, easier_low_mkt)) {
                        results.push_back(*arb);
                    }
                }
            }
        }
        return results;
    }

    std::vector<ArbOpportunity> scan_asset_price_lattices(
        const std::vector<MarketBook>& all_markets) const {

        std::vector<ArbOpportunity> results;
        std::map<std::pair<std::string, std::string>, std::vector<MarketBook>> groups;
        for (const auto& m : all_markets) {
            if (!m.is_open()) continue;
            if (m.asset_terms.market_type == AssetMarketType::None) continue;
            if (m.asset_terms.asset_symbol.empty() || m.asset_terms.window_end.empty()) continue;
            groups[{m.asset_terms.asset_symbol, m.asset_terms.window_end}].push_back(m);
        }

        for (const auto& [key, group] : groups) {
            const std::string group_id = key.first + "@" + key.second;
            std::vector<MarketBook> range_markets;
            std::vector<MarketBook> strike_markets;
            for (const auto& m : group) {
                if (m.asset_terms.market_type == AssetMarketType::Range) {
                    range_markets.push_back(m);
                } else if (m.asset_terms.market_type == AssetMarketType::AboveBelow &&
                           m.asset_terms.strike.has_value()) {
                    strike_markets.push_back(m);
                }
            }

            if (is_complete_range_partition(range_markets)) {
                const auto candidate_lots = build_candidate_lots(range_markets);
                if (auto range_arb = optimize_basket(
                        ArbKind::RangePartitionBasket, group_id, range_markets,
                        LegSide::BuyYes, 1.0, candidate_lots)) {
                    results.push_back(*range_arb);
                }
            }

            std::sort(strike_markets.begin(), strike_markets.end(),
                      [](const MarketBook& a, const MarketBook& b) {
                          return *a.asset_terms.strike < *b.asset_terms.strike;
                      });

            for (std::size_t i = 0; i < strike_markets.size(); ++i) {
                for (std::size_t j = i + 1; j < strike_markets.size(); ++j) {
                    const auto& low_strike_mkt = strike_markets[i];
                    const auto& high_strike_mkt = strike_markets[j];
                    if (*high_strike_mkt.asset_terms.strike <= *low_strike_mkt.asset_terms.strike) {
                        continue;
                    }
                    if (auto mono_arb = evaluate_implication_pair(
                            ArbKind::StrikeMonotonicity, group_id,
                            high_strike_mkt, low_strike_mkt)) {
                        results.push_back(*mono_arb);
                    }
                }
            }
        }
        return results;
    }


    // Cross-Venue Arbitrage Scanner: matches Polymarket US and Kalshi sports contracts by
    // CanonicalContractKey (`sport:YYYYMMDD:teamA_teamB:ML/SPREAD/TOTAL`) and checks both:
    //   Direction 1: BUY_YES(Polymarket US) + BUY_NO(Kalshi)
    //   Direction 2: BUY_YES(Kalshi)        + BUY_NO(Polymarket US)
    // using each venue's exact fee schedule (Polymarket US banker's round vs Kalshi round-up).
    std::vector<ArbOpportunity> scan_cross_venue_books(
        const std::vector<MarketBook>& poly_books,
        const std::vector<MarketBook>& kalshi_books,
        const FeeSchedule& kalshi_fees = FeeSchedule(0.0700, 0.0, true)) const {

        std::vector<ArbOpportunity> results;
        std::map<std::string, MarketBook> poly_by_key;
        for (const auto& b : poly_books) {
            if (!b.is_open()) continue;
            const std::string k = b.canonical_key.to_string();
            if (!k.empty()) poly_by_key[k] = b;
        }

        for (const auto& kb : kalshi_books) {
            if (!kb.is_open()) continue;
            const std::string k = kb.canonical_key.to_string();
            if (k.empty()) continue;
            auto it = poly_by_key.find(k);
            if (it == poly_by_key.end()) continue;

            const MarketBook& pb = it->second;
            const double days = std::min(pb.days_to_expiry(), kb.days_to_expiry());
            if (days > max_days_to_expiry_) continue;

            const std::vector<MarketBook> pair_books = {pb, kb};
            const auto candidate_lots = build_candidate_lots(pair_books);

            std::optional<ArbOpportunity> best;
            for (double q : candidate_lots) {
                // Direction 1: BUY_YES on Polymarket US + BUY_NO on Kalshi
                if (auto fy_poly = sweep_buy_yes(pb, q, fees_)) {
                    if (auto fn_kal = sweep_buy_no(kb, q, kalshi_fees)) {
                        const double sum_raw = fy_poly->raw_notional_usd + fn_kal->raw_notional_usd;
                        const double sum_fees = fy_poly->taker_fee_usd + fn_kal->taker_fee_usd;
                        const double sum_total = fy_poly->total_cost_usd + fn_kal->total_cost_usd;
                        const double payout = q * 1.0;
                        const double net_profit = payout - sum_total;
                        const double roi_pct = (net_profit / sum_total) * 100.0;
                        const double apy_pct = compute_annualized_apy(roi_pct, days);

                        if (net_profit >= min_net_profit_usd_ &&
                            apy_pct >= min_annualized_apy_pct_ &&
                            (!best || net_profit > best->locked_profit_usd)) {
                            std::vector<ArbLegInstruction> legs = {
                                {pb.market_slug, LegSide::BuyYes, q,
                                 fy_poly->worst_limit_px, fy_poly->vwap_price,
                                 fy_poly->taker_fee_usd, fy_poly->total_cost_usd},
                                {kb.market_slug, LegSide::BuyNo, q,
                                 fn_kal->worst_limit_px, fn_kal->vwap_price,
                                 fn_kal->taker_fee_usd, fn_kal->total_cost_usd}
                            };
                            best = ArbOpportunity{
                                ArbKind::CrossVenueSportsArb,
                                k,
                                q,
                                sum_raw,
                                sum_fees,
                                sum_total,
                                payout,
                                net_profit,
                                roi_pct,
                                days,
                                apy_pct,
                                std::move(legs),
                                std::nullopt
                            };
                        }
                    }
                }

                // Direction 2: BUY_YES on Kalshi + BUY_NO on Polymarket US
                if (auto fy_kal = sweep_buy_yes(kb, q, kalshi_fees)) {
                    if (auto fn_poly = sweep_buy_no(pb, q, fees_)) {
                        const double sum_raw = fy_kal->raw_notional_usd + fn_poly->raw_notional_usd;
                        const double sum_fees = fy_kal->taker_fee_usd + fn_poly->taker_fee_usd;
                        const double sum_total = fy_kal->total_cost_usd + fn_poly->total_cost_usd;
                        const double payout = q * 1.0;
                        const double net_profit = payout - sum_total;
                        const double roi_pct = (net_profit / sum_total) * 100.0;
                        const double apy_pct = compute_annualized_apy(roi_pct, days);

                        if (net_profit >= min_net_profit_usd_ &&
                            apy_pct >= min_annualized_apy_pct_ &&
                            (!best || net_profit > best->locked_profit_usd)) {
                            std::vector<ArbLegInstruction> legs = {
                                {kb.market_slug, LegSide::BuyYes, q,
                                 fy_kal->worst_limit_px, fy_kal->vwap_price,
                                 fy_kal->taker_fee_usd, fy_kal->total_cost_usd},
                                {pb.market_slug, LegSide::BuyNo, q,
                                 fn_poly->worst_limit_px, fn_poly->vwap_price,
                                 fn_poly->taker_fee_usd, fn_poly->total_cost_usd}
                            };
                            best = ArbOpportunity{
                                ArbKind::CrossVenueSportsArb,
                                k,
                                q,
                                sum_raw,
                                sum_fees,
                                sum_total,
                                payout,
                                net_profit,
                                roi_pct,
                                days,
                                apy_pct,
                                std::move(legs),
                                std::nullopt
                            };
                        }
                    }
                }
            }

            if (best) {
                results.push_back(*best);
            }
        }
        return results;
    }


    // Cross-Venue Maker-Lead Scanner: rests a 0%-fee limit order on Polymarket US and hedges
    // immediately as taker on Kalshi (eliminating Polymarket US's 0.1170 taker fee).
    std::vector<MakerLeadQuote> scan_cross_venue_maker_leads(
        const std::vector<MarketBook>& poly_books,
        const std::vector<MarketBook>& kalshi_books,
        double lot_qty = 10.0,
        double target_profit_per_set = 0.015,
        const FeeSchedule& kalshi_fees = FeeSchedule(0.0700, 0.0, true)) const {

        std::vector<MakerLeadQuote> leads;
        std::map<std::string, MarketBook> poly_by_key;
        for (const auto& b : poly_books) {
            if (!b.is_open() || b.bids.empty() || b.offers.empty()) continue;
            const std::string k = b.canonical_key.to_string();
            if (!k.empty()) poly_by_key[k] = b;
        }

        for (const auto& kb : kalshi_books) {
            if (!kb.is_open()) continue;
            const std::string k = kb.canonical_key.to_string();
            if (k.empty()) continue;
            auto it = poly_by_key.find(k);
            if (it == poly_by_key.end()) continue;

            const MarketBook& pb = it->second;
            const double days = std::min(pb.days_to_expiry(), kb.days_to_expiry());
            if (days > max_days_to_expiry_) continue;

            const double tick = std::max(pb.tick_size, 0.001);

            // Direction 1: Rest 0%-fee BUY_YES bid on Polymarket US, hedge BUY_NO on Kalshi
            if (auto hedge_no = sweep_buy_no(kb, lot_qty, kalshi_fees)) {
                const double max_maker_px =
                    ((lot_qty * (1.0 - target_profit_per_set)) - hedge_no->total_cost_usd) / lot_qty;
                double snapped_bid = std::floor((max_maker_px + 1e-9) / tick) * tick;
                snapped_bid = std::min(snapped_bid, pb.offers.front().price - tick);

                if (snapped_bid > 0.01 && snapped_bid >= pb.bids.front().price - 0.03) {
                    const double rebate_usd = fees_.maker_rebate(lot_qty, snapped_bid);
                    const double total_cost = (snapped_bid * lot_qty) - rebate_usd + hedge_no->total_cost_usd;
                    const double locked_profit = lot_qty - total_cost;
                    const double roi_pct = (total_cost > 0.0) ? (locked_profit / total_cost) * 100.0 : 0.0;
                    const double apy_pct = compute_annualized_apy(roi_pct, days);

                    if (locked_profit >= min_net_profit_usd_ && passes_capital_efficiency(roi_pct, days)) {
                        leads.push_back(MakerLeadQuote{
                            ArbKind::CrossVenueSportsArb,
                            k,
                            pb.market_slug,
                            LegSide::BuyYes,
                            lot_qty,
                            snapped_bid,
                            pb.bids.front().price,
                            pb.offers.front().price,
                            rebate_usd,
                            hedge_no->total_cost_usd,
                            locked_profit,
                            days,
                            apy_pct
                        });
                    }
                }
            }

            // Direction 2: Rest 0%-fee BUY_NO bid on Polymarket US (i.e. 1.0 - YES_offer), hedge BUY_YES on Kalshi
            if (auto hedge_yes = sweep_buy_yes(kb, lot_qty, kalshi_fees)) {
                const double max_maker_no_px =
                    ((lot_qty * (1.0 - target_profit_per_set)) - hedge_yes->total_cost_usd) / lot_qty;
                double snapped_no_bid = std::floor((max_maker_no_px + 1e-9) / tick) * tick;
                const double cur_no_bid = 1.0 - pb.offers.front().price;
                const double cur_no_ask = 1.0 - pb.bids.front().price;
                snapped_no_bid = std::min(snapped_no_bid, cur_no_ask - tick);

                if (snapped_no_bid > 0.01 && snapped_no_bid >= cur_no_bid - 0.03) {
                    const double rebate_usd = fees_.maker_rebate(lot_qty, snapped_no_bid);
                    const double total_cost = (snapped_no_bid * lot_qty) - rebate_usd + hedge_yes->total_cost_usd;
                    const double locked_profit = lot_qty - total_cost;
                    const double roi_pct = (total_cost > 0.0) ? (locked_profit / total_cost) * 100.0 : 0.0;
                    const double apy_pct = compute_annualized_apy(roi_pct, days);

                    if (locked_profit >= min_net_profit_usd_ && passes_capital_efficiency(roi_pct, days)) {
                        leads.push_back(MakerLeadQuote{
                            ArbKind::CrossVenueSportsArb,
                            k,
                            pb.market_slug,
                            LegSide::BuyNo,
                            lot_qty,
                            snapped_no_bid,
                            cur_no_bid,
                            cur_no_ask,
                            rebate_usd,
                            hedge_yes->total_cost_usd,
                            locked_profit,
                            days,
                            apy_pct
                        });
                    }
                }
            }
        }
        return leads;
    }

    std::vector<MakerLeadQuote> scan_near_arb_maker_leads(
        const std::vector<MarketBook>& all_markets,
        double lot_qty = 25.0,
        double target_profit_per_set = 0.015) const {

        std::vector<MakerLeadQuote> leads;
        std::map<std::string, std::vector<MarketBook>> exclusive_by_event;
        std::map<std::string, std::vector<MarketBook>> sports_ladders;

        for (const auto& m : all_markets) {
            if (!m.is_open() || m.bids.empty() || m.offers.empty()) continue;
            if (m.sports_ladder.kind != SportsLadderKind::None &&
                !m.sports_ladder.ladder_group_key.empty()) {
                sports_ladders[m.sports_ladder.ladder_group_key].push_back(m);
            } else if (m.group_structure == ProductGroupStructure::ExclusiveGroup &&
                       !m.event_slug.empty()) {
                exclusive_by_event[m.event_slug].push_back(m);
            }
        }

        for (const auto& [ev_slug, group] : exclusive_by_event) {
            if (group.size() < 2 || group.size() > 20) continue;
            double sum_bids = 0.0, sum_offers = 0.0;
            for (const auto& m : group) {
                sum_bids += m.bids.front().price;
                sum_offers += m.offers.front().price;
            }
            if (sum_bids > 1.35 || sum_offers < 0.65) continue;

            if (auto q = compute_maker_lead_quote(
                    ArbKind::EventYesBasket, ev_slug, group, lot_qty, target_profit_per_set)) {
                if (q->maker_bid_px >= q->current_best_bid - (2.0 * 0.01) &&
                    passes_capital_efficiency(
                        (q->projected_locked_profit_usd / (lot_qty - q->projected_locked_profit_usd)) * 100.0,
                        q->days_to_expiry)) {
                    leads.push_back(*q);
                }
            }
        }

        for (auto& [key, group] : sports_ladders) {
            if (group.size() < 2) continue;
            std::sort(group.begin(), group.end(),
                      [](const MarketBook& a, const MarketBook& b) {
                          return a.sports_ladder.threshold < b.sports_ladder.threshold;
                      });
            for (std::size_t i = 0; i < group.size(); ++i) {
                for (std::size_t j = i + 1; j < group.size(); ++j) {
                    if (group[j].sports_ladder.threshold <= group[i].sports_ladder.threshold + 1e-6) {
                        continue;
                    }
                    const ArbKind kind =
                        (group[j].sports_ladder.kind == SportsLadderKind::SpreadMargin)
                            ? ArbKind::SpreadLadderMonotonicity
                            : ArbKind::TotalLadderMonotonicity;
                    if (auto q = compute_implication_maker_lead(
                            kind, key, group[j], group[i], lot_qty, target_profit_per_set)) {
                        if (q->maker_bid_px >= q->current_best_bid - (2.0 * 0.01) &&
                            passes_capital_efficiency(
                                (q->projected_locked_profit_usd / (lot_qty - q->projected_locked_profit_usd)) * 100.0,
                                q->days_to_expiry)) {
                            leads.push_back(*q);
                        }
                    }
                }
            }
        }

        return leads;
    }

    std::optional<MakerLeadQuote> compute_maker_lead_quote(
        ArbKind kind,
        const std::string& group_id,
        const std::vector<MarketBook>& outcomes,
        double lot_qty = 25.0,
        double target_profit_per_set = 0.015) const {

        if (outcomes.size() < 2) return std::nullopt;

        std::size_t widest_idx = 0;
        double max_spread = -1.0;

        for (std::size_t i = 0; i < outcomes.size(); ++i) {
            if (outcomes[i].bids.empty() || outcomes[i].offers.empty()) return std::nullopt;
            const double spread = outcomes[i].offers.front().price - outcomes[i].bids.front().price;
            if (spread > max_spread) {
                max_spread = spread;
                widest_idx = i;
            }
        }

        double hedge_cost_usd = 0.0;
        for (std::size_t i = 0; i < outcomes.size(); ++i) {
            if (i == widest_idx) continue;
            auto fill = sweep_buy_yes(outcomes[i], lot_qty, fees_);
            if (!fill) return std::nullopt;
            hedge_cost_usd += fill->total_cost_usd;
        }

        const auto& lead = outcomes[widest_idx];
        const double max_maker_px =
            ((lot_qty * (1.0 - target_profit_per_set)) - hedge_cost_usd) / lot_qty;

        const double tick = std::max(lead.tick_size, 0.001);
        double snapped_bid = std::floor((max_maker_px + 1e-9) / tick) * tick;
        snapped_bid = std::min(snapped_bid, lead.offers.front().price - tick);

        if (snapped_bid <= 0.01) return std::nullopt;

        const double rebate_usd = fees_.maker_rebate(lot_qty, snapped_bid);
        const double total_cost = (snapped_bid * lot_qty) - rebate_usd + hedge_cost_usd;
        const double locked_profit = (lot_qty * 1.0) - total_cost;

        if (locked_profit < min_net_profit_usd_ || total_cost <= 0.0) return std::nullopt;

        const double days = group_max_days_to_expiry(outcomes);
        const double roi_pct = (locked_profit / total_cost) * 100.0;
        const double apy_pct = compute_annualized_apy(roi_pct, days);

        return MakerLeadQuote{
            kind,
            group_id,
            lead.market_slug,
            LegSide::BuyYes,
            lot_qty,
            snapped_bid,
            lead.bids.front().price,
            lead.offers.front().price,
            rebate_usd,
            hedge_cost_usd,
            locked_profit,
            days,
            apy_pct
        };
    }

    std::optional<MakerLeadQuote> compute_implication_maker_lead(
        ArbKind kind,
        const std::string& group_id,
        const MarketBook& implying_mkt,
        const MarketBook& implied_mkt,
        double lot_qty = 25.0,
        double target_profit_per_set = 0.015) const {

        // implying_mkt (harder) => implied_mkt (easier), so valid arb is BUY_YES(implied) + BUY_NO(implying).
        if (implied_mkt.bids.empty() || implied_mkt.offers.empty()) return std::nullopt;
        auto hedge_no = sweep_buy_no(implying_mkt, lot_qty, fees_);
        if (!hedge_no) return std::nullopt;

        const double max_maker_px =
            ((lot_qty * (1.0 - target_profit_per_set)) - hedge_no->total_cost_usd) / lot_qty;
        const double tick = std::max(implied_mkt.tick_size, 0.001);
        double snapped_bid = std::floor((max_maker_px + 1e-9) / tick) * tick;
        snapped_bid = std::min(snapped_bid, implied_mkt.offers.front().price - tick);

        if (snapped_bid <= 0.01) return std::nullopt;

        const double rebate_usd = fees_.maker_rebate(lot_qty, snapped_bid);
        const double total_cost = (snapped_bid * lot_qty) - rebate_usd + hedge_no->total_cost_usd;
        const double locked_profit = (lot_qty * 1.0) - total_cost;

        if (locked_profit < min_net_profit_usd_ || total_cost <= 0.0) return std::nullopt;

        const double days = std::max(implying_mkt.days_to_expiry(), implied_mkt.days_to_expiry());
        const double roi_pct = (locked_profit / total_cost) * 100.0;
        const double apy_pct = compute_annualized_apy(roi_pct, days);

        return MakerLeadQuote{
            kind,
            group_id,
            implied_mkt.market_slug,
            LegSide::BuyYes,
            lot_qty,
            snapped_bid,
            implied_mkt.bids.front().price,
            implied_mkt.offers.front().price,
            rebate_usd,
            hedge_no->total_cost_usd,
            locked_profit,
            days,
            apy_pct
        };
    }

private:
    FeeSchedule fees_;
    double min_net_profit_usd_;
    double max_sets_per_arb_;
    double max_days_to_expiry_;
    double min_annualized_apy_pct_;

    std::vector<double> build_candidate_lots(const std::vector<MarketBook>& books) const {
        double min_qty = 1.0;
        for (const auto& b : books) {
            min_qty = std::max(min_qty, b.min_trade_qty);
        }

        std::vector<double> lots = {1.0, 2.0, 5.0, 10.0, 25.0, 50.0, 100.0, 250.0, 500.0};
        for (const auto& b : books) {
            if (!b.offers.empty()) lots.push_back(b.offers.front().qty);
            if (!b.bids.empty()) lots.push_back(b.bids.front().qty);
        }

        std::vector<double> filtered;
        for (double q : lots) {
            if (q >= min_qty && q <= max_sets_per_arb_) {
                filtered.push_back(q);
            }
        }
        std::sort(filtered.begin(), filtered.end());
        filtered.erase(std::unique(filtered.begin(), filtered.end()), filtered.end());
        return filtered;
    }

    static bool is_complete_range_partition(std::vector<MarketBook>& ranges) {
        if (ranges.size() < 3 || ranges.size() > 20) return false;

        const MarketBook* below_tail = nullptr;
        const MarketBook* above_tail = nullptr;
        std::vector<const MarketBook*> interiors;

        for (const auto& m : ranges) {
            if (m.asset_terms.range_kind == RangeKind::Below &&
                m.asset_terms.range_upper.has_value()) {
                if (below_tail) return false;
                below_tail = &m;
            } else if (m.asset_terms.range_kind == RangeKind::Above &&
                       m.asset_terms.range_lower.has_value()) {
                if (above_tail) return false;
                above_tail = &m;
            } else if (m.asset_terms.range_kind == RangeKind::Interior &&
                       m.asset_terms.range_lower.has_value() &&
                       m.asset_terms.range_upper.has_value()) {
                interiors.push_back(&m);
            } else {
                return false;
            }
        }

        if (!below_tail || !above_tail || interiors.empty()) return false;

        std::sort(interiors.begin(), interiors.end(),
                  [](const MarketBook* a, const MarketBook* b) {
                      return *a->asset_terms.range_lower < *b->asset_terms.range_lower;
                  });

        constexpr double tol = 1.0 + 1e-4;
        if (std::abs(*interiors.front()->asset_terms.range_lower -
                     *below_tail->asset_terms.range_upper) > tol) {
            return false;
        }
        for (std::size_t i = 1; i < interiors.size(); ++i) {
            if (std::abs(*interiors[i]->asset_terms.range_lower -
                         *interiors[i - 1]->asset_terms.range_upper) > tol) {
                return false;
            }
        }
        if (std::abs(*above_tail->asset_terms.range_lower -
                     *interiors.back()->asset_terms.range_upper) > tol) {
            return false;
        }
        return true;
    }

    std::optional<ArbOpportunity> optimize_basket(
        ArbKind kind,
        const std::string& group_id,
        const std::vector<MarketBook>& books,
        LegSide side,
        double payout_per_set,
        const std::vector<double>& candidate_lots) const {

        const double days = group_max_days_to_expiry(books);
        if (days > max_days_to_expiry_) return std::nullopt;

        std::optional<ArbOpportunity> best;

        for (double q : candidate_lots) {
            double sum_raw = 0.0;
            double sum_fees = 0.0;
            double sum_total = 0.0;
            bool feasible = true;
            std::vector<ArbLegInstruction> legs;
            legs.reserve(books.size());

            for (const auto& b : books) {
                auto fill = (side == LegSide::BuyYes)
                                ? sweep_buy_yes(b, q, fees_)
                                : sweep_buy_no(b, q, fees_);
                if (!fill) {
                    feasible = false;
                    break;
                }
                sum_raw += fill->raw_notional_usd;
                sum_fees += fill->taker_fee_usd;
                sum_total += fill->total_cost_usd;

                legs.push_back(ArbLegInstruction{
                    b.market_slug,
                    side,
                    q,
                    fill->worst_limit_px,
                    fill->vwap_price,
                    fill->taker_fee_usd,
                    fill->total_cost_usd
                });
            }

            if (!feasible || sum_total <= 0.0) continue;

            const double guaranteed_payout = q * payout_per_set;
            const double net_profit = guaranteed_payout - sum_total;
            const double roi_pct = (net_profit / sum_total) * 100.0;
            const double apy_pct = compute_annualized_apy(roi_pct, days);

            if (net_profit >= min_net_profit_usd_ &&
                apy_pct >= min_annualized_apy_pct_ &&
                (!best || net_profit > best->locked_profit_usd)) {
                ArbOpportunity opp{
                    kind,
                    group_id,
                    q,
                    sum_raw,
                    sum_fees,
                    sum_total,
                    guaranteed_payout,
                    net_profit,
                    roi_pct,
                    days,
                    apy_pct,
                    std::move(legs),
                    std::nullopt
                };
                if (side == LegSide::BuyYes) {
                    opp.maker_lead_plan = compute_maker_lead_quote(kind, group_id, books, q);
                }
                best = std::move(opp);
            }
        }
        return best;
    }

    std::optional<ArbOpportunity> evaluate_implication_pair(
        ArbKind kind,
        const std::string& group_id,
        const MarketBook& implying_mkt,
        const MarketBook& implied_mkt) const {

        const double days = std::max(implying_mkt.days_to_expiry(), implied_mkt.days_to_expiry());
        if (days > max_days_to_expiry_) return std::nullopt;

        const std::vector<MarketBook> pair_books = {implying_mkt, implied_mkt};
        const auto candidate_lots = build_candidate_lots(pair_books);

        std::optional<ArbOpportunity> best;
        for (double q : candidate_lots) {
            // implying_mkt (harder) => implied_mkt (easier), so P(implied) >= P(implying).
            // Risk-free payout >= $1.00/set in all states requires BUY_YES(implied) + BUY_NO(implying).
            auto fill_yes_implied = sweep_buy_yes(implied_mkt, q, fees_);
            auto fill_no_implying = sweep_buy_no(implying_mkt, q, fees_);
            if (!fill_yes_implied || !fill_no_implying) continue;

            const double sum_raw = fill_yes_implied->raw_notional_usd + fill_no_implying->raw_notional_usd;
            const double sum_fees = fill_yes_implied->taker_fee_usd + fill_no_implying->taker_fee_usd;
            const double sum_total = fill_yes_implied->total_cost_usd + fill_no_implying->total_cost_usd;
            const double min_guaranteed_payout = q * 1.0;
            const double net_profit = min_guaranteed_payout - sum_total;
            const double roi_pct = (net_profit / sum_total) * 100.0;
            const double apy_pct = compute_annualized_apy(roi_pct, days);

            if (net_profit >= min_net_profit_usd_ &&
                apy_pct >= min_annualized_apy_pct_ &&
                (!best || net_profit > best->locked_profit_usd)) {
                std::vector<ArbLegInstruction> legs = {
                    {implied_mkt.market_slug, LegSide::BuyYes, q,
                     fill_yes_implied->worst_limit_px, fill_yes_implied->vwap_price,
                     fill_yes_implied->taker_fee_usd, fill_yes_implied->total_cost_usd},
                    {implying_mkt.market_slug, LegSide::BuyNo, q,
                     fill_no_implying->worst_limit_px, fill_no_implying->vwap_price,
                     fill_no_implying->taker_fee_usd, fill_no_implying->total_cost_usd}
                };
                best = ArbOpportunity{
                    kind,
                    group_id,
                    q,
                    sum_raw,
                    sum_fees,
                    sum_total,
                    min_guaranteed_payout,
                    net_profit,
                    roi_pct,
                    days,
                    apy_pct,
                    std::move(legs),
                    std::nullopt
                };
            }
        }
        return best;
    }
};

} // namespace poly_us