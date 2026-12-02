#include <cassert>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "arbitrage.hpp"
#include "orderbook.hpp"
#include "paper_executor.hpp"
#include "polymarket_us_client.hpp"
#include "ws_feed.hpp"

using namespace poly_us;

namespace {

const char* arb_kind_name(ArbKind k) {
    switch (k) {
        case ArbKind::EventYesBasket:           return "EVENT_YES_BASKET";
        case ArbKind::EventNoBasket:            return "EVENT_NO_BASKET";
        case ArbKind::RangePartitionBasket:     return "CRYPTO_RANGE_PARTITION";
        case ArbKind::StrikeMonotonicity:       return "STRIKE_MONOTONICITY";
        case ArbKind::DateLadderImplication:    return "DATE_LADDER_IMPLICATION";
        case ArbKind::SpreadLadderMonotonicity: return "SPREAD_LADDER_MONOTONICITY";
        case ArbKind::TotalLadderMonotonicity:  return "TOTAL_LADDER_MONOTONICITY";
        case ArbKind::CrossVenueSportsArb:      return "CROSS_VENUE_SPORTS_ARB";
    }
    return "UNKNOWN";
}

const char* status_name(BatchExecutionStatus s) {
    switch (s) {
        case BatchExecutionStatus::AllLegsFilled:           return "ALL_LEGS_FILLED";
        case BatchExecutionStatus::CompletedViaSpreadCross: return "RESCUED_VIA_SPREAD_CROSS";
        case BatchExecutionStatus::UnwoundPartialFill:      return "PARTIAL_FILL_UNWOUND";
        case BatchExecutionStatus::RejectedZeroFill:        return "REJECTED_ZERO_FILL";
    }
    return "UNKNOWN";
}

MarketBook make_event_meta(std::string slug,
                           std::string event_slug,
                           std::string question,
                           std::string end_date = "2026-11-18T23:59:59Z") {
    MarketBook b;
    b.market_slug = std::move(slug);
    b.event_slug = std::move(event_slug);
    b.question = std::move(question);
    b.end_date = std::move(end_date);
    b.infer_product_structure();
    return b;
}

class CsvPaperLogger {
public:
    explicit CsvPaperLogger(const std::string& filename) : filename_(filename) {
        if (filename_.empty()) return;
        std::ofstream out(filename_, std::ios::out | std::ios::trunc);
        if (out.is_open()) {
            out << "poll_idx,kind,group_id,legs_requested,legs_filled_at_limit,optimal_qty,"
                   "days_to_expiry,annualized_apy_pct,"
                   "expected_cost_usd,expected_fees_usd,expected_profit_usd,status,"
                   "realized_cost_usd,realized_fees_usd,latency_slippage_usd,realized_profit_usd,"
                   "maker_lead_slug,maker_bid_px,maker_projected_profit_usd\n";
        }
    }

    void log_execution(int poll_idx,
                       const ArbOpportunity& opp,
                       const PaperBatchReport& rep) const {
        if (filename_.empty()) return;
        std::ofstream out(filename_, std::ios::out | std::ios::app);
        if (!out.is_open()) return;

        std::string ml_slug = opp.maker_lead_plan ? opp.maker_lead_plan->lead_market_slug : "";
        double ml_px = opp.maker_lead_plan ? opp.maker_lead_plan->maker_bid_px : 0.0;
        double ml_prof = opp.maker_lead_plan ? opp.maker_lead_plan->projected_locked_profit_usd : 0.0;

        out << poll_idx << ","
            << arb_kind_name(opp.kind) << ","
            << "\"" << opp.group_id << "\","
            << rep.legs_requested << ","
            << rep.legs_filled_at_limit << ","
            << std::fixed << std::setprecision(2)
            << opp.optimal_qty << ","
            << opp.days_to_expiry << ","
            << opp.annualized_apy_pct << ","
            << opp.total_cost_usd << ","
            << opp.total_fees_usd << ","
            << opp.locked_profit_usd << ","
            << status_name(rep.status) << ","
            << rep.realized_cost_usd << ","
            << rep.realized_fees_usd << ","
            << rep.latency_slippage_usd << ","
            << rep.realized_profit_usd << ","
            << "\"" << ml_slug << "\","
            << std::setprecision(3) << ml_px << ","
            << std::setprecision(2) << ml_prof << "\n";
    }

private:
    std::string filename_;
};

void print_opportunity(const ArbOpportunity& opp) {
    std::cout << "  [+] TAKER SIGNAL: " << arb_kind_name(opp.kind) << " | Group: " << opp.group_id << "\n"
              << "      Optimal Lot (C*) : " << std::fixed << std::setprecision(2) << opp.optimal_qty
              << " sets | Gross: $" << opp.gross_cost_usd
              << " | Taker Fees: $" << opp.total_fees_usd
              << " | Total Cost: $" << opp.total_cost_usd << "\n"
              << "      Guaranteed Payout: $" << opp.guaranteed_payout_usd
              << " | Locked Net Profit: $" << opp.locked_profit_usd
              << " (" << opp.net_roi_pct << "% ROI | Expiry: " << opp.days_to_expiry
              << "d | APY: " << opp.annualized_apy_pct << "%)\n";

    for (const auto& leg : opp.legs) {
        std::cout << "        -> Leg [" << (leg.side == LegSide::BuyYes ? "BUY_YES" : "BUY_NO ")
                  << "] " << std::left << std::setw(36) << leg.market_slug
                  << std::right << " qty=" << std::setw(6) << leg.qty
                  << " vwap=$" << std::setprecision(4) << leg.expected_vwap
                  << " limit=$" << leg.limit_px
                  << " fee=$" << std::setprecision(2) << leg.expected_fee_usd << "\n";
    }

    if (opp.maker_lead_plan) {
        const auto& ml = *opp.maker_lead_plan;
        std::cout << "      [Maker-Lead Alternative] Rest 0%-fee BID on `" << ml.lead_market_slug
                  << "` @ $" << std::setprecision(3) << ml.maker_bid_px
                  << " (Rebate: +$" << std::setprecision(2) << ml.maker_rebate_usd
                  << ") -> Projected Profit: $" << ml.projected_locked_profit_usd
                  << " (" << ml.annualized_apy_pct << "% APY)\n";
    }
}

void print_maker_lead(const MakerLeadQuote& ml) {
    std::cout << "  [~] MAKER-LEAD (" << arb_kind_name(ml.kind) << ") | " << ml.group_id << "\n"
              << "      Rest 0%-fee " << (ml.lead_side == LegSide::BuyYes ? "BUY_YES" : "BUY_NO")
              << " BID on `" << ml.lead_market_slug << "` @ $"
              << std::fixed << std::setprecision(3) << ml.maker_bid_px
              << " (BBO: $" << ml.current_best_bid << " / $" << ml.current_best_offer << ")"
              << " | Lot: " << std::setprecision(0) << ml.lot_qty << " sets"
              << " | Hedge: $" << std::setprecision(2) << ml.hedge_legs_taker_cost_usd
              << " | Profit: $" << ml.projected_locked_profit_usd
              << " (" << ml.days_to_expiry << "d | " << ml.annualized_apy_pct << "% APY)\n";
}

void print_batch_report(const PaperBatchReport& rep, int latency_ms) {
    std::cout << "      [Paper Execution @ t0 + " << latency_ms << "ms] Status: "
              << status_name(rep.status)
              << " (" << rep.legs_filled_at_limit << "/" << rep.legs_requested << " legs at limit)\n"
              << "      Realized Cost: $" << std::fixed << std::setprecision(2) << rep.realized_cost_usd
              << " | Fees: $" << rep.realized_fees_usd
              << " | Latency Slippage: $" << rep.latency_slippage_usd
              << " | Realized Locked PnL: $" << rep.realized_profit_usd << "\n";
}

void print_diagnostics(const std::vector<MarketBook>& books,
                       const std::map<std::string, std::vector<MarketBook>>& by_event,
                       double max_days,
                       const std::vector<MarketBook>& kalshi_books = {}) {
    int n_excl = 0, n_spread = 0, n_total = 0, n_crypto_range = 0, n_crypto_strike = 0, n_in_window = 0;
    for (const auto& b : books) {
        if (b.days_to_expiry() <= max_days) ++n_in_window;
        if (b.group_structure == ProductGroupStructure::ExclusiveGroup &&
            b.asset_terms.market_type == AssetMarketType::None) ++n_excl;
        if (b.sports_ladder.kind == SportsLadderKind::SpreadMargin) ++n_spread;
        if (b.sports_ladder.kind == SportsLadderKind::TotalScore) ++n_total;
        if (b.asset_terms.market_type == AssetMarketType::Range) ++n_crypto_range;
        if (b.asset_terms.market_type == AssetMarketType::AboveBelow) ++n_crypto_strike;
    }

    std::cout << "  [DIAG] Breakdown of " << books.size() << " books (" << n_in_window
              << " settling <= " << max_days << "d): "
              << "Exclusive=" << n_excl << " | SpreadLadders=" << n_spread
              << " | TotalLadders=" << n_total << " | CryptoRange=" << n_crypto_range
              << " | CryptoStrike=" << n_crypto_strike << "\n";

    struct TightCandidate {
        std::string kind;
        std::string id;
        std::size_t legs;
        double best_offer_sum;
        double days;
    };
    std::vector<TightCandidate> tight;

    for (const auto& [ev_slug, grp] : by_event) {
        if (grp.size() < 2) continue;
        bool all_excl = true;
        double offer_sum = 0.0, bid_sum = 0.0, d = 0.0;
        for (const auto& m : grp) {
            if (m.group_structure != ProductGroupStructure::ExclusiveGroup || m.offers.empty()) {
                all_excl = false;
                break;
            }
            offer_sum += m.offers.front().price;
            if (!m.bids.empty()) bid_sum += m.bids.front().price;
            d = std::max(d, m.days_to_expiry());
        }
        if (all_excl && bid_sum <= 1.35 && offer_sum >= 0.65) {
            tight.push_back({"EXCLUSIVE_YES", ev_slug, grp.size(), offer_sum, d});
        }
    }

    std::map<std::string, std::vector<MarketBook>> ladders;
    for (const auto& b : books) {
        if (b.sports_ladder.kind != SportsLadderKind::None &&
            !b.sports_ladder.ladder_group_key.empty() &&
            !b.bids.empty() && !b.offers.empty()) {
            ladders[b.sports_ladder.ladder_group_key].push_back(b);
        }
    }
    for (auto& [lkey, lgrp] : ladders) {
        if (lgrp.size() < 2) continue;
        std::sort(lgrp.begin(), lgrp.end(), [](const MarketBook& a, const MarketBook& b) {
            return a.sports_ladder.threshold < b.sports_ladder.threshold;
        });
        for (std::size_t i = 0; i + 1 < lgrp.size(); ++i) {
            const auto& low_m = lgrp[i];
            const auto& high_m = lgrp[i + 1];
            const double implied_no_high = 1.0 - high_m.bids.front().price;
            const double pair_sum = low_m.offers.front().price + implied_no_high;
            const double d = std::max(low_m.days_to_expiry(), high_m.days_to_expiry());
            tight.push_back({"SPORTS_LADDER", low_m.market_slug + " vs " + high_m.market_slug, 2, pair_sum, d});
        }
    }

    if (!kalshi_books.empty()) {
        std::map<std::string, MarketBook> poly_by_ckey;
        for (const auto& b : books) {
            const std::string ck = b.canonical_key.to_string();
            if (!ck.empty()) poly_by_ckey[ck] = b;
        }
        int matched_cv = 0;
        for (const auto& kb : kalshi_books) {
            const std::string ck = kb.canonical_key.to_string();
            if (ck.empty()) continue;
            auto it = poly_by_ckey.find(ck);
            if (it == poly_by_ckey.end()) continue;
            ++matched_cv;
            const auto& pb = it->second;
            if (!pb.offers.empty() && !kb.bids.empty()) {
                const double cost1 = pb.offers.front().price + (1.0 - kb.bids.front().price);
                tight.push_back({"CROSS_VENUE", pb.market_slug + " + " + kb.market_slug, 2, cost1, pb.days_to_expiry()});
            }
            if (!kb.offers.empty() && !pb.bids.empty()) {
                const double cost2 = kb.offers.front().price + (1.0 - pb.bids.front().price);
                tight.push_back({"CROSS_VENUE", kb.market_slug + " + " + pb.market_slug, 2, cost2, pb.days_to_expiry()});
            }
        }
        std::cout << "  [DIAG] Cross-Venue Kalshi Sports Books: " << kalshi_books.size()
                  << " fetched | Matched Canonical Contracts: " << matched_cv << "\n";
    }

    std::sort(tight.begin(), tight.end(), [](const TightCandidate& a, const TightCandidate& b) {
        return a.best_offer_sum < b.best_offer_sum;
    });

    const std::size_t show_n = std::min<std::size_t>(tight.size(), 5);
    for (std::size_t i = 0; i < show_n; ++i) {
        std::cout << "    -> Tightest #" << (i + 1) << " [" << tight[i].kind << "] "
                  << tight[i].id << " (" << tight[i].legs << " legs, "
                  << std::fixed << std::setprecision(1) << tight[i].days << "d): "
                  << "Sum of Best Offers = $" << std::setprecision(3) << tight[i].best_offer_sum << "\n";
    }
}

void run_schema_verification_suite(const std::string& csv_path,
                                   double theta,
                                   double maker_rebate,
                                   double max_days,
                                   double min_apy) {
    const std::string bar(78, '=');
    const std::string dash(78, '-');

    std::cout << bar << "\n"
              << "POLYMARKET US C++20 ARBITRAGE & PAPER EXECUTION ENGINE (VERIFICATION SUITE)\n"
              << "Fee Tier: Theta=" << theta << " | Maker Rebate=" << maker_rebate
              << " | Filters: max_days=" << max_days << "d, min_apy=" << min_apy << "%\n"
              << bar << "\n";

    assert( std::abs(FeeSchedule::bankers_round_cents(0.005) - 0.00) < 1e-9 );
    assert( std::abs(FeeSchedule::bankers_round_cents(0.015) - 0.02) < 1e-9 );
    assert( std::abs(FeeSchedule::bankers_round_cents(0.025) - 0.02) < 1e-9 );
    assert( std::abs(FeeSchedule::bankers_round_cents(0.035) - 0.04) < 1e-9 );
    std::cout << "[PASS] Unit Assertion 1: Banker's rounding (round-half-to-even) verified.\n";

    FeeSchedule fees(theta, maker_rebate);
    PolymarketUSArbScanner scanner(fees, 0.10, 500.0, max_days, min_apy);
    PaperBatchExecutor paper_exec(5000.0, fees, 1.0);
    CsvPaperLogger logger(csv_path);

    auto gta_nov = *PolymarketUSPublicClient::parse_book_json(R"({
        "marketData": {
            "marketSlug": "prdc-gtavi-11-19-2026",
            "state": "MARKET_STATE_OPEN",
            "bids": [{"px": {"value": "0.99", "currency": "USD"}, "qty": "500"}],
            "offers": [{"px": {"value": "0.99", "currency": "USD"}, "qty": "500"}]
        }
    })", make_event_meta("prdc-gtavi-11-19-2026", "gtavi", "GTA VI released by Nov 19, 2026", "2026-11-19T23:59:59Z"));

    auto gta_dec = *PolymarketUSPublicClient::parse_book_json(R"({
        "marketData": {
            "marketSlug": "prdc-gtavi-12-31-2026",
            "state": "MARKET_STATE_OPEN",
            "bids": [{"px": {"value": "0.99", "currency": "USD"}, "qty": "500"}],
            "offers": [{"px": {"value": "0.99", "currency": "USD"}, "qty": "500"}]
        }
    })", make_event_meta("prdc-gtavi-12-31-2026", "gtavi", "GTA VI released by Dec 31, 2026", "2026-12-31T23:59:59Z"));

    assert(gta_nov.group_structure == ProductGroupStructure::DirectionalGroup);
    assert(scanner.scan_multi_outcome_event("gtavi", {gta_nov, gta_dec}).empty());
    std::cout << "[PASS] Unit Assertion 2: `prdc-gtavi` cumulative date-ladder false-positive blocked.\n";

    auto afcs_ind = *PolymarketUSPublicClient::parse_book_json(R"({
        "marketData": {
            "marketSlug": "tec-nfl-afcsouth-2027-01-10-w-ind",
            "state": "MARKET_STATE_OPEN",
            "offers": [{"px": {"value": "0.01", "currency": "USD"}, "qty": "500"}]
        }
    })", make_event_meta("tec-nfl-afcsouth-2027-01-10-w-ind", "nfl-afcsouth-2027-01-10-w", "Indy", "2027-01-10T23:59:59Z"));
    auto afcs_jax = *PolymarketUSPublicClient::parse_book_json(R"({
        "marketData": {
            "marketSlug": "tec-nfl-afcsouth-2027-01-10-w-jax",
            "state": "MARKET_STATE_OPEN",
            "offers": [{"px": {"value": "0.97", "currency": "USD"}, "qty": "500"}]
        }
    })", make_event_meta("tec-nfl-afcsouth-2027-01-10-w-jax", "nfl-afcsouth-2027-01-10-w", "Jax", "2027-01-10T23:59:59Z"));
    auto afcs_ten = *PolymarketUSPublicClient::parse_book_json(R"({
        "marketData": {
            "marketSlug": "tec-nfl-afcsouth-2027-01-10-w-ten",
            "state": "MARKET_STATE_OPEN",
            "offers": [{"px": {"value": "0.01", "currency": "USD"}, "qty": "500"}]
        }
    })", make_event_meta("tec-nfl-afcsouth-2027-01-10-w-ten", "nfl-afcsouth-2027-01-10-w", "Ten", "2027-01-10T23:59:59Z"));
    assert(scanner.scan_multi_outcome_event("nfl-afcsouth-2027-01-10-w", {afcs_ind, afcs_jax, afcs_ten}).empty());
    std::cout << "[PASS] Unit Assertion 3: Low-APY / multi-month capital lockup filtered out.\n";

    std::cout << "\n[1] Scanning 4-Way Exclusive Title Event (`tec-nfl-afcn-2026`)...\n";

    auto meta_a = make_event_meta("tec-nfl-afcn-2026-bal", "tec-nfl-afcn-2026", "Ravens win AFC North");
    auto meta_b = make_event_meta("tec-nfl-afcn-2026-cin", "tec-nfl-afcn-2026", "Bengals win AFC North");
    auto meta_c = make_event_meta("tec-nfl-afcn-2026-pit", "tec-nfl-afcn-2026", "Steelers win AFC North");
    auto meta_d = make_event_meta("tec-nfl-afcn-2026-cle", "tec-nfl-afcn-2026", "Browns win AFC North");

    auto book_a = *PolymarketUSPublicClient::parse_book_json(R"({
        "marketData": {
            "marketSlug": "tec-nfl-afcn-2026-bal",
            "state": "MARKET_STATE_OPEN",
            "bids": [{"px": {"value": "0.41", "currency": "USD"}, "qty": "200"}],
            "offers": [
                {"px": {"value": "0.43", "currency": "USD"}, "qty": "50"},
                {"px": {"value": "0.45", "currency": "USD"}, "qty": "250"}
            ]
        }
    })", meta_a);

    auto book_b = *PolymarketUSPublicClient::parse_book_json(R"({
        "marketData": {
            "marketSlug": "tec-nfl-afcn-2026-cin",
            "state": "MARKET_STATE_OPEN",
            "bids": [{"px": {"value": "0.26", "currency": "USD"}, "qty": "150"}],
            "offers": [
                {"px": {"value": "0.28", "currency": "USD"}, "qty": "50"},
                {"px": {"value": "0.30", "currency": "USD"}, "qty": "200"}
            ]
        }
    })", meta_b);

    auto book_c = *PolymarketUSPublicClient::parse_book_json(R"({
        "marketData": {
            "marketSlug": "tec-nfl-afcn-2026-pit",
            "state": "MARKET_STATE_OPEN",
            "bids": [{"px": {"value": "0.14", "currency": "USD"}, "qty": "150"}],
            "offers": [
                {"px": {"value": "0.18", "currency": "USD"}, "qty": "60"},
                {"px": {"value": "0.20", "currency": "USD"}, "qty": "200"}
            ]
        }
    })", meta_c);

    auto book_d = *PolymarketUSPublicClient::parse_book_json(R"({
        "marketData": {
            "marketSlug": "tec-nfl-afcn-2026-cle",
            "state": "MARKET_STATE_OPEN",
            "bids": [{"px": {"value": "0.04", "currency": "USD"}, "qty": "300"}],
            "offers": [
                {"px": {"value": "0.06", "currency": "USD"}, "qty": "80"},
                {"px": {"value": "0.08", "currency": "USD"}, "qty": "200"}
            ]
        }
    })", meta_d);

    std::vector<MarketBook> event_books = {book_a, book_b, book_c, book_d};
    auto event_arbs = scanner.scan_multi_outcome_event("tec-nfl-afcn-2026", event_books);
    assert(!event_arbs.empty());

    std::map<std::string, MarketBook> post_latency_event_books = {
        {book_a.market_slug, book_a},
        {book_b.market_slug, book_b},
        {book_c.market_slug, book_c},
        {book_d.market_slug, book_d}
    };

    for (const auto& opp : event_arbs) {
        print_opportunity(opp);
        if (auto rep = paper_exec.execute_batch_after_latency(opp, post_latency_event_books)) {
            print_batch_report(*rep, 45);
            logger.log_execution(1, opp, *rep);
            assert(rep->status == BatchExecutionStatus::AllLegsFilled);
        }
    }

    std::vector<MarketBook> poll2_depleted_books;
    for (const auto& b : event_books) {
        poll2_depleted_books.push_back(paper_exec.apply_shadow_depletion(b));
    }
    assert(scanner.scan_multi_outcome_event("tec-nfl-afcn-2026", poll2_depleted_books).empty());
    std::cout << "[PASS] Unit Assertion 4: Shadow book depletion prevented duplicate fill on Poll 2.\n";

    std::cout << dash << "\n"
              << "[2] Scanning Automated BTC Price Lattice (`btc@2026-11-18T21:00:00Z`)...\n";

    MarketBook r_below = PolymarketUSPublicClient::parse_market_metadata_node(MiniJsonParser::parse(R"({
        "slug": "cpc-btc-below-90000-2100z",
        "orderPriceMinTickSize": "0.01",
        "minimumTradeQty": "1",
        "assetPriceTerms": {
            "marketType": "ASSET_PRICE_MARKET_TYPE_RANGE",
            "asset": {"assetClass": "ASSET_CLASS_CRYPTO", "symbol": "btc"},
            "windowEnd": "2026-11-18T21:00:00Z",
            "rangeUpper": {"value": "90000.00", "currency": "USD"},
            "rangeKind": "ASSET_PRICE_RANGE_KIND_BELOW"
        }
    })"));
    r_below.bids = {{0.26, 100.0}};
    r_below.offers = {{0.28, 100.0}};

    MarketBook r_mid = PolymarketUSPublicClient::parse_market_metadata_node(MiniJsonParser::parse(R"({
        "slug": "cpc-btc-range-90000-91000-2100z",
        "orderPriceMinTickSize": "0.01",
        "minimumTradeQty": "1",
        "assetPriceTerms": {
            "marketType": "ASSET_PRICE_MARKET_TYPE_RANGE",
            "asset": {"assetClass": "ASSET_CLASS_CRYPTO", "symbol": "btc"},
            "windowEnd": "2026-11-18T21:00:00Z",
            "rangeLower": {"value": "90000.00", "currency": "USD"},
            "rangeUpper": {"value": "91000.00", "currency": "USD"},
            "rangeKind": "ASSET_PRICE_RANGE_KIND_INTERIOR"
        }
    })"));
    r_mid.bids = {{0.39, 100.0}};
    r_mid.offers = {{0.41, 100.0}};

    MarketBook r_above = *PolymarketUSPublicClient::parse_book_json(R"({
        "marketData": {
            "marketSlug": "cpc-btc-above-91000-2100z",
            "state": "MARKET_STATE_OPEN",
            "bids": [{"px": {"value": "0.23", "currency": "USD"}, "qty": "100"}],
            "offers": [{"px": {"value": "0.25", "currency": "USD"}, "qty": "100"}]
        }
    })", PolymarketUSPublicClient::parse_market_metadata_node(MiniJsonParser::parse(R"({
        "slug": "cpc-btc-above-91000-2100z",
        "orderPriceMinTickSize": "0.01",
        "minimumTradeQty": "1",
        "assetPriceTerms": {
            "marketType": "ASSET_PRICE_MARKET_TYPE_RANGE",
            "asset": {"assetClass": "ASSET_CLASS_CRYPTO", "symbol": "btc"},
            "windowEnd": "2026-11-18T21:00:00Z",
            "rangeLower": {"value": "91000.00", "currency": "USD"},
            "rangeKind": "ASSET_PRICE_RANGE_KIND_ABOVE"
        }
    })")));

    MarketBook s_low = PolymarketUSPublicClient::parse_market_metadata_node(MiniJsonParser::parse(R"({
        "slug": "cpc-btc-strike-above-90000-2100z",
        "orderPriceMinTickSize": "0.01",
        "minimumTradeQty": "1",
        "assetPriceTerms": {
            "marketType": "ASSET_PRICE_MARKET_TYPE_ABOVE_BELOW",
            "asset": {"assetClass": "ASSET_CLASS_CRYPTO", "symbol": "btc"},
            "windowEnd": "2026-11-18T21:00:00Z",
            "strike": {"value": "90000.00", "currency": "USD"}
        }
    })"));
    s_low.bids = {{0.39, 100.0}};
    s_low.offers = {{0.42, 75.0}, {0.45, 100.0}};

    MarketBook s_high = PolymarketUSPublicClient::parse_market_metadata_node(MiniJsonParser::parse(R"({
        "slug": "cpc-btc-strike-above-90500-2100z",
        "orderPriceMinTickSize": "0.01",
        "minimumTradeQty": "1",
        "assetPriceTerms": {
            "marketType": "ASSET_PRICE_MARKET_TYPE_ABOVE_BELOW",
            "asset": {"assetClass": "ASSET_CLASS_CRYPTO", "symbol": "btc"},
            "windowEnd": "2026-11-18T21:00:00Z",
            "strike": {"value": "90500.00", "currency": "USD"}
        }
    })"));
    s_high.bids = {{0.48, 75.0}, {0.45, 100.0}};
    s_high.offers = {{0.51, 100.0}};

    std::vector<MarketBook> lattice_books = {r_below, r_mid, r_above, s_low, s_high};
    auto lattice_arbs = scanner.scan_asset_price_lattices(lattice_books);
    assert(lattice_arbs.size() == 2);

    MarketBook r_above_shocked = r_above;
    r_above_shocked.offers = {{0.25, 40.0}, {0.27, 100.0}};

    std::map<std::string, MarketBook> post_latency_lattice_books = {
        {r_below.market_slug, r_below},
        {r_mid.market_slug, r_mid},
        {r_above.market_slug, r_above_shocked},
        {s_low.market_slug, s_low},
        {s_high.market_slug, s_high}
    };

    for (const auto& opp : lattice_arbs) {
        print_opportunity(opp);
        if (auto rep = paper_exec.execute_batch_after_latency(opp, post_latency_lattice_books)) {
            print_batch_report(*rep, 45);
            logger.log_execution(2, opp, *rep);
        }
    }

    std::cout << dash << "\n"
              << "[3] Scanning Sports Spread (`asc-`) & Total Score (`tsc-`) Directional Ladders...\n";

    auto asc_3pt5 = *PolymarketUSPublicClient::parse_book_json(R"({
        "marketData": {
            "marketSlug": "asc-nfl-kc-phi-2026-11-18-neg-3pt5",
            "state": "MARKET_STATE_OPEN",
            "bids": [{"px": {"value": "0.37", "currency": "USD"}, "qty": "50"}],
            "offers": [{"px": {"value": "0.40", "currency": "USD"}, "qty": "50"}]
        }
    })", make_event_meta("asc-nfl-kc-phi-2026-11-18-neg-3pt5", "nfl-kc-phi-2026-11-18", "Chiefs win by > 3.5"));

    auto asc_6pt5 = *PolymarketUSPublicClient::parse_book_json(R"({
        "marketData": {
            "marketSlug": "asc-nfl-kc-phi-2026-11-18-neg-6pt5",
            "state": "MARKET_STATE_OPEN",
            "bids": [{"px": {"value": "0.46", "currency": "USD"}, "qty": "50"}],
            "offers": [{"px": {"value": "0.49", "currency": "USD"}, "qty": "50"}]
        }
    })", make_event_meta("asc-nfl-kc-phi-2026-11-18-neg-6pt5", "nfl-kc-phi-2026-11-18", "Chiefs win by > 6.5"));

    auto tsc_44_5 = *PolymarketUSPublicClient::parse_book_json(R"({
        "marketData": {
            "marketSlug": "tsc-nfl-ne-den-2026-11-18-44-5",
            "state": "MARKET_STATE_OPEN",
            "bids": [{"px": {"value": "0.38", "currency": "USD"}, "qty": "50"}],
            "offers": [{"px": {"value": "0.41", "currency": "USD"}, "qty": "50"}]
        }
    })", make_event_meta("tsc-nfl-ne-den-2026-11-18-44-5", "nfl-ne-den-2026-11-18", "Total points over 44.5"));

    auto tsc_47_5 = *PolymarketUSPublicClient::parse_book_json(R"({
        "marketData": {
            "marketSlug": "tsc-nfl-ne-den-2026-11-18-47-5",
            "state": "MARKET_STATE_OPEN",
            "bids": [{"px": {"value": "0.47", "currency": "USD"}, "qty": "50"}],
            "offers": [{"px": {"value": "0.50", "currency": "USD"}, "qty": "50"}]
        }
    })", make_event_meta("tsc-nfl-ne-den-2026-11-18-47-5", "nfl-ne-den-2026-11-18", "Total points over 47.5"));

    std::vector<MarketBook> sports_books = {asc_3pt5, asc_6pt5, tsc_44_5, tsc_47_5};
    auto sports_arbs = scanner.scan_sports_directional_ladders(sports_books);
    assert(sports_arbs.size() == 2);

    std::map<std::string, MarketBook> post_latency_sports_books = {
        {asc_3pt5.market_slug, asc_3pt5},
        {asc_6pt5.market_slug, asc_6pt5},
        {tsc_44_5.market_slug, tsc_44_5},
        {tsc_47_5.market_slug, tsc_47_5}
    };

    for (const auto& opp : sports_arbs) {
        print_opportunity(opp);
        if (auto rep = paper_exec.execute_batch_after_latency(opp, post_latency_sports_books)) {
            print_batch_report(*rep, 45);
            logger.log_execution(3, opp, *rep);
        }
    }

    auto near_leads = scanner.scan_near_arb_maker_leads(sports_books, 25.0, 0.015);
    assert(!near_leads.empty());
    std::cout << "[PASS] Unit Assertion 5: Near-arb Maker-Lead scanner found " << near_leads.size()
              << " fast-turning 0%-fee quoting opportunities.\n";

    // Anti-regression check: efficiently ordered strikes (YES(low) > YES(high)) must NEVER fire.
    MarketBook eff_low = s_low;
    eff_low.bids = {{0.94, 500.0}};
    eff_low.offers = {{0.95, 500.0}};
    MarketBook eff_high = s_high;
    eff_high.bids = {{0.05, 500.0}};
    eff_high.offers = {{0.06, 500.0}};
    assert(scanner.scan_asset_price_lattices({eff_low, eff_high}).empty());
    std::cout << "[PASS] Unit Assertion 6: Efficiently ordered strike ladder (YES_low > YES_high) blocked.\n";

    std::cout << dash << "\n"
              << "[4] Scanning Cross-Venue Sports Arbitrage (Polymarket US vs. Kalshi)...\n";

    auto poly_nfl_ml = *PolymarketUSPublicClient::parse_book_json(R"({
        "marketData": {
            "marketSlug": "aec-nfl-lac-bal-2026-11-18-bal",
            "state": "MARKET_STATE_OPEN",
            "bids": [{"px": {"value": "0.52", "currency": "USD"}, "qty": "100"}],
            "offers": [{"px": {"value": "0.54", "currency": "USD"}, "qty": "100"}]
        }
    })", make_event_meta("aec-nfl-lac-bal-2026-11-18-bal", "nfl-lac-bal-2026-11-18", "Ravens beat Chargers"));

    MarketBook kalshi_meta;
    kalshi_meta.venue = ExchangeVenue::Kalshi;
    kalshi_meta.market_slug = "KXNFLGAME-26NOV18LACBAL-BAL";
    kalshi_meta.event_slug = "KXNFLGAME-26NOV18LACBAL";
    kalshi_meta.end_date = "2026-11-18T23:59:59Z";
    kalshi_meta.canonical_key = KalshiPublicClient::parse_kalshi_canonical_key(kalshi_meta.market_slug);

    // Kalshi reciprocal orderbook: YES bid at $0.61 -> synthetic NO ask is $1.00 - $0.61 = $0.39!
    auto kalshi_nfl_ml = *KalshiPublicClient::parse_kalshi_orderbook_json(R"({
        "orderbook_fp": {
            "yes_dollars": [["0.59", "100"], ["0.61", "100"]],
            "no_dollars":  [["0.36", "100"], ["0.38", "100"]]
        }
    })", kalshi_meta);

    auto cv_arbs = scanner.scan_cross_venue_books({poly_nfl_ml}, {kalshi_nfl_ml});
    assert(cv_arbs.size() == 1);
    std::map<std::string, MarketBook> post_latency_cv_books = {
        {poly_nfl_ml.market_slug, poly_nfl_ml},
        {kalshi_nfl_ml.market_slug, kalshi_nfl_ml}
    };
    for (const auto& opp : cv_arbs) {
        print_opportunity(opp);
        if (auto rep = paper_exec.execute_batch_after_latency(opp, post_latency_cv_books)) {
            print_batch_report(*rep, 45);
            logger.log_execution(4, opp, *rep);
        }
    }
    std::cout << "[PASS] Unit Assertion 7: Cross-venue Polymarket US + Kalshi canonical matcher & reciprocal book arb verified.\n";

    std::cout << dash << "\n"
              << "[5] Verifying .env Loader, OpenSSL Ed25519 Signing, & Incremental WS L2 Delta Feed...\n";

    {
        std::ofstream env_out("/tmp/test_poly_ws.env");
        env_out << "# test env\n"
                << "KEY_ID_POLY = test-poly-key\n"
                << "SECRET_KEY_POLY = AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=\n"
                << "KEY_ID_KALSHI = test-kalshi-key\n"
                << "PRIVATE_KEY = -----BEGIN PRIVATE KEY-----\n"
                << "MC4CAQAwBQYDK2VwBCIEIH//////////////////////////////////////////\n"
                << "-----END PRIVATE KEY-----\n";
    }
    auto loaded_creds = ApiCredentials::load("/tmp/test_poly_ws.env");
    std::remove("/tmp/test_poly_ws.env");
    assert(loaded_creds.has_poly() && loaded_creds.poly_key_id == "test-poly-key");
    assert(loaded_creds.has_kalshi() &&
           loaded_creds.kalshi_private_pem.find("-----BEGIN PRIVATE KEY-----") != std::string::npos &&
           loaded_creds.kalshi_private_pem.find("-----END PRIVATE KEY-----") != std::string::npos);

    const std::string ed_sig = CryptoSigner::sign_polymarket_us(loaded_creds.poly_secret_key, "1700000000000GET/v1/ws/markets");
    assert(!ed_sig.empty());
    auto ws_frame = TlsWebSocketClient::encode_frame(0x01, "{\"ping\":1}", true);
    assert(ws_frame.size() == 2 + 4 + 10);
    std::cout << "[PASS] Unit Assertion 8: .env multi-line PEM loader, OpenSSL Ed25519 signing, & RFC6455 framing verified.\n";

    PaperBatchExecutor ws_paper_exec(5000.0, fees, 1.0);
    DualWsArbitrageEngine ws_engine(loaded_creds, scanner, ws_paper_exec, max_days, true);
    ws_engine.register_poly_markets({poly_nfl_ml});
    ws_engine.register_kalshi_markets({kalshi_meta});

    auto opps_p1 = ws_engine.on_poly_ws_message(R"({
        "subscriptionType": "SUBSCRIPTION_TYPE_MARKET_DATA",
        "marketData": {
            "marketSlug": "aec-nfl-lac-bal-2026-11-18-bal",
            "state": "MARKET_STATE_OPEN",
            "bids": [{"px": {"value": "0.52", "currency": "USD"}, "qty": "100"}],
            "offers": [{"px": {"value": "0.54", "currency": "USD"}, "qty": "100"}]
        }
    })");
    assert(opps_p1.empty());

    auto opps_k1 = ws_engine.on_kalshi_ws_message(R"({
        "type": "orderbook_snapshot",
        "sid": 1,
        "seq": 1,
        "msg": {
            "market_ticker": "KXNFLGAME-26NOV18LACBAL-BAL",
            "yes_dollars_fp": [["0.5500", "100.00"]],
            "no_dollars_fp":  [["0.4200", "100.00"]]
        }
    })");
    assert(opps_k1.empty());

    auto opps_k2 = ws_engine.on_kalshi_ws_message(R"({
        "type": "orderbook_delta",
        "sid": 1,
        "seq": 2,
        "msg": {
            "market_ticker": "KXNFLGAME-26NOV18LACBAL-BAL",
            "price_dollars": "0.6200",
            "delta_fp": "100.00",
            "side": "yes"
        }
    })");
    assert(opps_k2.size() == 1);
    const auto lsum = ws_engine.latency_summary();
    assert(lsum.count == 3 && lsum.p99_us >= 0.0);
    std::cout << "[PASS] Unit Assertion 9: Incremental WS L2 delta triggered cross-venue arb in "
              << std::fixed << std::setprecision(1) << lsum.p50_us << " us (p99=" << lsum.p99_us << " us).\n";

    const auto& sum = paper_exec.summary();
    std::cout << bar << "\n"
              << "PAPER EXECUTION PORTFOLIO SUMMARY (ALL ASSERTIONS PASSED)\n"
              << dash << "\n"
              << "  Batches Submitted        : " << sum.total_batches_submitted << "\n"
              << "  Clean Limit Fills        : " << sum.full_fills << "\n"
              << "  Spread-Cross Rescues     : " << sum.spread_cross_rescues << "\n"
              << "  Orphaned-Leg Unwinds     : " << sum.partial_fill_unwinds << "\n"
              << "  Capital Deployed         : $" << std::fixed << std::setprecision(2) << sum.capital_deployed_usd << "\n"
              << "  Cumulative Taker Fees    : $" << sum.cumulative_fees_paid_usd << "\n"
              << "  Latency Slippage Drag    : $" << sum.cumulative_slippage_usd << "\n"
              << "  Net Locked Arbitrage PnL : $" << sum.net_locked_pnl_usd << "\n"
              << "  CSV Audit Log Written To : " << csv_path << "\n"
              << bar << "\n";
}

void run_live_polling_loop(int max_polls,
                           int poll_interval_ms,
                           int simulated_latency_ms,
                           const std::string& csv_path,
                           double theta,
                           double maker_rebate,
                           double max_days,
                           double min_apy,
                           bool show_maker_leads,
                           bool diag_mode,
                           bool sports_only,
                           bool cross_venue,
                           const std::string& log_path,
                           const std::string& game_filter,
                           bool list_games_only) {
    PolymarketUSPublicClient client("https://gateway.polymarket.us");
    FeeSchedule fees(theta, maker_rebate);
    PolymarketUSArbScanner scanner(fees, 0.05, 500.0, max_days, min_apy);
    PaperBatchExecutor paper_exec(5000.0, fees, 1.0);
    CsvPaperLogger logger(csv_path);

    std::cout << "Starting Live Polymarket US Polling & Paper Execution Loop...\n"
              << "  Gateway     : https://gateway.polymarket.us (endDateMax=" << max_days << "d, sort=volume24hr)\n"
              << "  Fee Tier    : Theta=" << theta << " | Maker Rebate=" << maker_rebate << "\n"
              << "  Capital Filt: max_days=" << max_days << "d | min_apy=" << min_apy << "%\n"
              << "  Polls       : " << max_polls << " (interval: " << poll_interval_ms << "ms)\n"
              << "  Latency Test: Re-fetching target L2 books at t0 + " << simulated_latency_ms << "ms\n"
              << "  CSV Output  : " << csv_path << "\n\n";

    std::map<std::string, MarketBook> meta_by_slug;
    std::vector<MarketBook> unique_metas;
    std::vector<MarketBook> matched_kalshi_metas;
    std::size_t total_kalshi_fetched = 0;

    for (int poll = 1; poll <= max_polls; ++poll) {
        const auto t_start = std::chrono::steady_clock::now();

        // Discover market metadata ONCE at startup (and refresh every 50 polls) so individual polls
        // only fetch live L2 `/book` orderbooks in ~0.5 - 2.0 seconds!
        if (poll == 1 || (poll - 1) % 300 == 0) {
            meta_by_slug.clear();
            unique_metas.clear();

            auto event_mkts = client.fetch_active_events_full(30, max_days, 12);
            auto sports_mkts = client.fetch_liquid_markets_paginated("sports", 50.0, max_days, 50, 2);
            std::vector<MarketBook> crypto_mkts;
            std::vector<MarketBook> finance_mkts;
            if (!sports_only && game_filter.empty()) {
                crypto_mkts = client.fetch_liquid_markets_paginated("crypto", 50.0, max_days, 50, 2);
                finance_mkts = client.fetch_liquid_markets_paginated("finance", 50.0, max_days, 50, 1);
            }

            if (event_mkts.empty() && sports_mkts.empty() && crypto_mkts.empty() && finance_mkts.empty()) {
                std::cout << "[!] Network sandbox cannot reach gateway.polymarket.us (or 0 markets matched).\n"
                          << "    Running deterministic verification suite (--verify):\n\n";
                run_schema_verification_suite(csv_path, theta, maker_rebate, max_days, min_apy);
                return;
            }

            for (const auto& m : event_mkts) meta_by_slug[m.market_slug] = m;
            for (const auto& m : sports_mkts) meta_by_slug[m.market_slug] = m;
            for (const auto& m : crypto_mkts) meta_by_slug[m.market_slug] = m;
            for (const auto& m : finance_mkts) meta_by_slug[m.market_slug] = m;

            if (list_games_only) {
                std::map<std::string, int> ev_counts;
                for (const auto& [slug, meta] : meta_by_slug) {
                    if (meta.days_to_expiry() <= max_days && !meta.event_slug.empty()) {
                        ev_counts[meta.event_slug]++;
                    }
                }
                std::cout << "Available Near-Term Events (<= " << max_days << "d):\n";
                for (const auto& [ev, cnt] : ev_counts) {
                    std::cout << "  - " << std::left << std::setw(32) << ev << " (" << cnt << " markets)\n";
                }
                return;
            }

            for (const auto& [slug, meta] : meta_by_slug) {
                if (meta.days_to_expiry() > max_days) continue;
                // Skip individual player prop markets (`astatc-`) since they have no Dutch-book or Kalshi arb
                if (meta.product_prefix == "astatc") continue;

                if (!game_filter.empty()) {
                    if (slug.find(game_filter) == std::string::npos &&
                        meta.event_slug.find(game_filter) == std::string::npos) {
                        continue;
                    }
                } else if (sports_only) {
                    const bool is_sport_slug =
                        (slug.find("-nfl-") != std::string::npos ||
                         slug.find("-nba-") != std::string::npos ||
                         slug.find("-nhl-") != std::string::npos ||
                         slug.find("-cfb-") != std::string::npos ||
                         slug.find("-cbb-") != std::string::npos ||
                         slug.find("-mlb-") != std::string::npos ||
                         slug.find("-mls-") != std::string::npos);
                    if (!is_sport_slug &&
                        meta.sports_ladder.kind == SportsLadderKind::None &&
                        meta.canonical_key.kind == CanonicalMarketKind::None) {
                        continue;
                    }
                }
                unique_metas.push_back(meta);
            }

            if (cross_venue) {
                KalshiPublicClient kalshi_client;
                auto kalshi_metas = kalshi_client.fetch_sports_series_markets(max_days);
                if (!kalshi_metas.empty()) {
                    total_kalshi_fetched = kalshi_metas.size();
                    std::map<std::string, bool> poly_ckeys;
                    for (const auto& pm : unique_metas) {
                        const std::string ck = pm.canonical_key.to_string();
                        if (!ck.empty()) poly_ckeys[ck] = true;
                    }
                    std::vector<MarketBook> new_matched_kalshi;
                    for (const auto& km : kalshi_metas) {
                        if (poly_ckeys.count(km.canonical_key.to_string())) {
                            new_matched_kalshi.push_back(km);
                        }
                    }
                    if (!new_matched_kalshi.empty() || matched_kalshi_metas.empty()) {
                        matched_kalshi_metas = std::move(new_matched_kalshi);
                    }
                    std::cout << "  [Startup Discovery] Cached " << unique_metas.size()
                              << " target PolyUS books (filtered from " << meta_by_slug.size()
                              << " metas; skipped player props) + " << matched_kalshi_metas.size()
                              << " matched Kalshi books (from " << total_kalshi_fetched << " open Kalshi sports markets, "
                              << poly_ckeys.size() << " PolyUS canonical keys).\n";
                    if (matched_kalshi_metas.empty() && !poly_ckeys.empty()) {
                        std::cout << "    -> Sample PolyUS key : " << poly_ckeys.begin()->first << "\n"
                                  << "    -> Sample Kalshi key : " << kalshi_metas.front().canonical_key.to_string()
                                  << " (" << kalshi_metas.front().market_slug << ")\n";
                    }
                }
            }
        }

        auto raw_live_books = client.fetch_live_books_parallel(unique_metas, 64);
        std::vector<MarketBook> live_books;
        std::map<std::string, std::vector<MarketBook>> by_event;

        for (const auto& raw_b : raw_live_books) {
            MarketBook depleted_b = paper_exec.apply_shadow_depletion(raw_b);
            live_books.push_back(depleted_b);
            if (!depleted_b.event_slug.empty()) {
                by_event[depleted_b.event_slug].push_back(depleted_b);
            }
        }

        std::vector<ArbOpportunity> tick_signals;
        for (const auto& [ev_slug, group] : by_event) {
            auto opps = scanner.scan_multi_outcome_event(ev_slug, group);
            tick_signals.insert(tick_signals.end(), opps.begin(), opps.end());
        }
        auto lattice_opps = scanner.scan_asset_price_lattices(live_books);
        tick_signals.insert(tick_signals.end(), lattice_opps.begin(), lattice_opps.end());

        std::vector<MarketBook> ungrouped_sports;
        for (const auto& b : live_books) {
            if (b.event_slug.empty() || by_event[b.event_slug].size() < 2) {
                ungrouped_sports.push_back(b);
            }
        }
        auto sports_opps = scanner.scan_sports_directional_ladders(ungrouped_sports);
        tick_signals.insert(tick_signals.end(), sports_opps.begin(), sports_opps.end());

        std::vector<MarketBook> kalshi_live_books;
        if (cross_venue && !matched_kalshi_metas.empty()) {
            KalshiPublicClient kalshi_client;
            kalshi_live_books = kalshi_client.fetch_orderbooks_for_matched(matched_kalshi_metas, 64);
            auto cv_opps = scanner.scan_cross_venue_books(live_books, kalshi_live_books);
            tick_signals.insert(tick_signals.end(), cv_opps.begin(), cv_opps.end());
        }

        std::vector<MakerLeadQuote> maker_leads;
        if (show_maker_leads) {
            if (cross_venue && !kalshi_live_books.empty()) {
                auto cv_leads = scanner.scan_cross_venue_maker_leads(live_books, kalshi_live_books, 10.0, 0.015);
                maker_leads.insert(maker_leads.end(), cv_leads.begin(), cv_leads.end());
            }
            auto single_leads = scanner.scan_near_arb_maker_leads(live_books, 25.0, 0.015);
            maker_leads.insert(maker_leads.end(), single_leads.begin(), single_leads.end());
        }

        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t_start)
                                    .count();

        std::ostringstream poll_line;
        poll_line << "[Poll " << poll << "/" << max_polls << " (pre-filtered from "
                  << meta_by_slug.size() << " metas) | " << elapsed_ms << "ms] Scanned "
                  << live_books.size() << " PolyUS L2 books"
                  << (cross_venue ? (" + " + std::to_string(kalshi_live_books.size()) + " Kalshi books") : "")
                  << " across " << by_event.size() << " events -> "
                  << tick_signals.size() << " taker signals"
                  << (show_maker_leads ? (", " + std::to_string(maker_leads.size()) + " maker leads") : "")
                  << ".\n";
        std::cout << poll_line.str();
        if (!log_path.empty()) {
            std::ofstream lout(log_path, std::ios::out | std::ios::app);
            if (lout.is_open()) lout << poll_line.str();
        }

        if (diag_mode || poll == 1) {
            print_diagnostics(live_books, by_event, max_days, kalshi_live_books);
        }

        for (const auto& opp : tick_signals) {
            print_opportunity(opp);

            if (simulated_latency_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(simulated_latency_ms));
            }
            std::vector<MarketBook> poly_leg_metas;
            std::vector<MarketBook> kalshi_leg_metas;
            for (const auto& leg : opp.legs) {
                if (auto it = meta_by_slug.find(leg.market_slug); it != meta_by_slug.end()) {
                    poly_leg_metas.push_back(it->second);
                } else {
                    bool found_kalshi = false;
                    for (const auto& kb : kalshi_live_books) {
                        if (kb.market_slug == leg.market_slug) {
                            kalshi_leg_metas.push_back(kb);
                            found_kalshi = true;
                            break;
                        }
                    }
                    if (!found_kalshi) {
                        MarketBook m_meta;
                        m_meta.market_slug = leg.market_slug;
                        poly_leg_metas.push_back(m_meta);
                    }
                }
            }

            std::map<std::string, MarketBook> post_latency_books;
            if (!poly_leg_metas.empty()) {
                for (const auto& rb : client.fetch_live_books_parallel(poly_leg_metas, 16)) {
                    post_latency_books[rb.market_slug] = rb;
                }
            }
            if (!kalshi_leg_metas.empty()) {
                KalshiPublicClient kalshi_refetch_client;
                for (const auto& kb : kalshi_refetch_client.fetch_orderbooks_for_matched(kalshi_leg_metas, 12)) {
                    post_latency_books[kb.market_slug] = kb;
                }
            }

            if (auto rep = paper_exec.execute_batch_after_latency(opp, post_latency_books)) {
                print_batch_report(*rep, simulated_latency_ms);
                logger.log_execution(poll, opp, *rep);
            }
        }

        if (show_maker_leads && !maker_leads.empty()) {
            const std::size_t limit_show = std::min<std::size_t>(maker_leads.size(), 5);
            for (std::size_t i = 0; i < limit_show; ++i) {
                print_maker_lead(maker_leads[i]);
            }
        }

        if (poll < max_polls) {
            std::this_thread::sleep_for(std::chrono::milliseconds(poll_interval_ms));
        }
    }

    const auto& sum = paper_exec.summary();
    std::cout << "\nLIVE PAPER SESSION SUMMARY: "
              << sum.total_batches_submitted << " batches | "
              << sum.full_fills << " full fills | "
              << sum.spread_cross_rescues << " rescues | "
              << sum.partial_fill_unwinds << " unwinds | "
              << "Locked Net PnL: $" << std::fixed << std::setprecision(2) << sum.net_locked_pnl_usd
              << " (logged to " << csv_path << ")\n";
}


void run_websocket_streaming_loop(double hours,
                                const std::string& env_path,
                                const std::string& csv_path,
                                double theta,
                                double maker_rebate,
                                double max_days,
                                double min_apy,
                                bool sports_only,
                                bool cross_venue,
                                const std::string& log_path,
                                const std::string& game_filter) {
    ApiCredentials creds = ApiCredentials::load(env_path);
    std::cout << "Starting Dual-Venue Event-Driven WebSocket Arbitrage Engine...\n"
              << "  Credentials : PolyUS=" << (creds.has_poly() ? "OK" : "MISSING")
              << " | Kalshi=" << (creds.has_kalshi() ? "OK" : "MISSING") << " (from " << env_path << ")\n"
              << "  Fee Tier    : Theta=" << theta << " | Maker Rebate=" << maker_rebate << "\n"
              << "  Duration    : " << hours << "h | Game Filter: " << (game_filter.empty() ? "ALL" : game_filter) << "\n"
              << "  CSV Output  : " << csv_path << "\n\n";

    PolymarketUSPublicClient client("https://gateway.polymarket.us");
    auto event_mkts = client.fetch_active_events_full(100, max_days, 16);
    auto sports_mkts = client.fetch_liquid_markets_paginated("sports", 10.0, max_days, 100, 4);
    std::vector<MarketBook> crypto_mkts;
    if (!sports_only && game_filter.empty()) {
        crypto_mkts = client.fetch_liquid_markets_paginated("crypto", 50.0, max_days, 50, 2);
    }

    std::map<std::string, MarketBook> meta_by_slug;
    for (const auto& m : event_mkts) meta_by_slug[m.market_slug] = m;
    for (const auto& m : sports_mkts) meta_by_slug[m.market_slug] = m;
    for (const auto& m : crypto_mkts) meta_by_slug[m.market_slug] = m;

    std::vector<MarketBook> target_poly;
    for (const auto& [slug, meta] : meta_by_slug) {
        if (meta.days_to_expiry() > max_days) continue;
        if (meta.product_prefix == "astatc") continue;
        if (!game_filter.empty() &&
            slug.find(game_filter) == std::string::npos &&
            meta.event_slug.find(game_filter) == std::string::npos) {
            continue;
        }
        target_poly.push_back(meta);
    }

    std::vector<MarketBook> matched_kalshi;
    if (cross_venue) {
        KalshiPublicClient kalshi_client;
        auto kalshi_metas = kalshi_client.fetch_sports_series_markets(max_days);
        std::map<std::string, bool> poly_ckeys;
        for (const auto& pm : target_poly) {
            const std::string ck = pm.canonical_key.to_string();
            if (!ck.empty()) poly_ckeys[ck] = true;
        }
        for (const auto& km : kalshi_metas) {
            if (poly_ckeys.count(km.canonical_key.to_string())) {
                matched_kalshi.push_back(km);
            }
        }
    }

    std::cout << "  [WS Discovery] Subscribing to " << target_poly.size() << " PolyUS slugs + "
              << matched_kalshi.size() << " matched Kalshi tickers.\n";

    FeeSchedule fees(theta, maker_rebate);
    PolymarketUSArbScanner scanner(fees, 0.05, 500.0, max_days, min_apy);
    PaperBatchExecutor paper_exec(5000.0, fees, 1.0);
    CsvPaperLogger logger(csv_path);

    DualWsArbitrageEngine engine(creds, scanner, paper_exec, max_days, cross_venue);
    engine.register_poly_markets(target_poly);
    engine.register_kalshi_markets(matched_kalshi);

    engine.run_streaming(hours, log_path, [&](int tick_id, const ArbOpportunity& opp, const PaperBatchReport& rep) {
        print_opportunity(opp);
        print_batch_report(rep, 0);
        logger.log_execution(tick_id, opp, rep);
        if (!log_path.empty()) {
            std::ofstream lout(log_path, std::ios::out | std::ios::app);
            if (lout.is_open()) {
                lout << "[WS SIGNAL #" << tick_id << "] " << arb_kind_name(opp.kind)
                     << " | " << opp.group_id << " | PnL=$" << std::fixed << std::setprecision(2)
                     << rep.realized_profit_usd << "\n";
            }
        }
    });

    const auto lsum = engine.latency_summary();
    const auto& sum = paper_exec.summary();
    std::cout << "\nWS STREAMING SUMMARY: PolyUpdates=" << engine.poly_update_count()
              << " | KalshiUpdates=" << engine.kalshi_update_count()
              << " | Tick-to-Signal p50=" << lsum.p50_us << "us p99=" << lsum.p99_us << "us\n"
              << "  Paper Batches=" << sum.total_batches_submitted
              << " | Full Fills=" << sum.full_fills
              << " | Locked Net PnL=$" << std::fixed << std::setprecision(2) << sum.net_locked_pnl_usd << "\n";
}

} // namespace

int main(int argc, char** argv) {
    bool verify_only = false;
    bool show_maker_leads = true;
    bool diag_mode = false;
    bool sports_only = false;
    bool cross_venue = true; // Enabled by default to compare Polymarket US vs Kalshi
    int max_polls = 10;
    int poll_interval_ms = 2000;
    int latency_ms = 50;
    double theta = 0.0695;
    double maker_rebate = 0.0;
    double max_days = 14.0;
    double min_apy = 20.0;
    std::string csv_path = "paper_trades.csv";
    std::string log_path = "";
    std::string game_filter = "";
    bool list_games_only = false;
    bool ws_mode = false;
    double ws_hours = 2.0;
    std::string env_path = ".env";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--verify" || arg == "--test") {
            verify_only = true;
        } else if (arg == "--diag") {
            diag_mode = true;
        } else if (arg == "--sports-only") {
            sports_only = true;
        } else if (arg == "--cross-venue") {
            cross_venue = true;
        } else if (arg == "--no-cross-venue") {
            cross_venue = false;
        } else if (arg == "--polls" && i + 1 < argc) {
            max_polls = std::stoi(argv[++i]);
        } else if (arg == "--ws") {
            ws_mode = true;
        } else if (arg == "--env" && i + 1 < argc) {
            env_path = argv[++i];
        } else if (arg == "--hours" && i + 1 < argc) {
            double hrs = std::stod(argv[++i]);
            ws_hours = hrs;
            max_polls = std::max(1, static_cast<int>((hrs * 3600.0 * 1000.0) / std::max(1000, poll_interval_ms)));
        } else if (arg == "--interval-ms" && i + 1 < argc) {
            poll_interval_ms = std::stoi(argv[++i]);
        } else if (arg == "--latency-ms" && i + 1 < argc) {
            latency_ms = std::stoi(argv[++i]);
        } else if (arg == "--theta" && i + 1 < argc) {
            theta = std::stod(argv[++i]);
        } else if (arg == "--maker-rebate" && i + 1 < argc) {
            maker_rebate = std::stod(argv[++i]);
        } else if (arg == "--max-days" && i + 1 < argc) {
            max_days = std::stod(argv[++i]);
        } else if (arg.rfind("--max-days", 0) == 0 && arg.size() > 10) {
            max_days = std::stod(arg.substr(10));
        } else if (arg == "--min-apy" && i + 1 < argc) {
            min_apy = std::stod(argv[++i]);
        } else if (arg == "--no-maker-leads") {
            show_maker_leads = false;
        } else if (arg == "--csv" && i + 1 < argc) {
            csv_path = argv[++i];
        } else if (arg == "--log" && i + 1 < argc) {
            log_path = argv[++i];
        } else if ((arg == "--game" || arg == "--event") && i + 1 < argc) {
            game_filter = argv[++i];
            sports_only = true;
        } else if (arg == "--list-games" || arg == "--list-events") {
            list_games_only = true;
        }
    }

    if (verify_only) {
        run_schema_verification_suite(csv_path, theta, maker_rebate, max_days, min_apy);
    } else if (ws_mode) {
        run_websocket_streaming_loop(ws_hours, env_path, csv_path, theta, maker_rebate,
                                     max_days, min_apy, sports_only, cross_venue,
                                     log_path, game_filter);
    } else {
        run_live_polling_loop(max_polls, poll_interval_ms, latency_ms, csv_path,
                              theta, maker_rebate, max_days, min_apy, show_maker_leads,
                              diag_mode, sports_only, cross_venue, log_path,
                              game_filter, list_games_only);
    }
    return 0;
}