#pragma once

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "arbitrage.hpp"

namespace poly_us {

enum class BatchExecutionStatus {
    AllLegsFilled,           // All N legs filled within limit_px + slippage_tolerance at t0 + delta_t
    CompletedViaSpreadCross, // Missing leg(s) crossed deeper L2 level because completing beat unwinding
    UnwoundPartialFill,      // Missing leg(s) moved too far; filled legs immediately unwound into L2 book
    RejectedZeroFill         // All legs missed, market closed, or liquidity already depleted in paper session
};

struct PaperBatchReport {
    std::string group_id;
    ArbKind kind;
    BatchExecutionStatus status;
    std::size_t legs_requested = 0;
    std::size_t legs_filled_at_limit = 0;
    double target_qty = 0.0;
    double expected_profit_usd = 0.0;
    double realized_cost_usd = 0.0;
    double realized_fees_usd = 0.0;
    double realized_profit_usd = 0.0;
    double latency_slippage_usd = 0.0;
};

struct PaperPortfolioSummary {
    int total_batches_submitted = 0;
    int full_fills = 0;
    int spread_cross_rescues = 0;
    int partial_fill_unwinds = 0;
    int skipped_already_depleted = 0;
    double starting_cash_usd = 0.0;
    double available_cash_usd = 0.0;
    double capital_deployed_usd = 0.0;
    double cumulative_fees_paid_usd = 0.0;
    double cumulative_slippage_usd = 0.0;
    double net_locked_pnl_usd = 0.0;
};

// Simulates Polymarket US `POST https://api.polymarket.us/v1/orders/batched`
// against a post-latency L2 order book snapshot (taken at t_0 + delta_t).
// Crucially maintains a **Shadow Depletion Ledger** (`shadow_consumed_`) so that in a live paper
// session, resting orders on `gateway.polymarket.us` that your paper bot already swept on Poll k
// cannot be double-counted on Poll k+1 unless new liquidity arrives on the live book!
class PaperBatchExecutor {
public:
    explicit PaperBatchExecutor(double starting_cash_usd = 5000.0,
                                FeeSchedule fee_schedule = FeeSchedule(0.0695, 0.0035),
                                double slippage_tolerance_ticks = 1.0)
        : starting_cash_usd_(starting_cash_usd),
          available_cash_usd_(starting_cash_usd),
          fees_(fee_schedule),
          slippage_tolerance_ticks_(slippage_tolerance_ticks) {}

    // Applies shadow order-book depletion to a freshly fetched MarketBook before scanning/executing
    MarketBook apply_shadow_depletion(const MarketBook& raw_book) {
        MarketBook adjusted = raw_book;

        // Subtract any shares our paper bot has already consumed from static price levels.
        // If the live book's raw quantity at a level changed (new liquidity or real market trade),
        // reset the shadow depletion for that level to reflect the fresh state.
        auto& bid_ledger = shadow_consumed_bids_[raw_book.market_slug];
        for (auto& lvl : adjusted.bids) {
            const int px_ticks = static_cast<int>(std::round(lvl.price * 10000.0));
            auto it = bid_ledger.find(px_ticks);
            if (it != bid_ledger.end()) {
                if (std::abs(lvl.qty - it->second.last_seen_raw_qty) > 1e-6) {
                    // Live exchange level changed! Release stale shadow lock
                    bid_ledger.erase(it);
                } else {
                    lvl.qty = std::max(0.0, lvl.qty - it->second.consumed_qty);
                }
            }
        }

        auto& offer_ledger = shadow_consumed_offers_[raw_book.market_slug];
        for (auto& lvl : adjusted.offers) {
            const int px_ticks = static_cast<int>(std::round(lvl.price * 10000.0));
            auto it = offer_ledger.find(px_ticks);
            if (it != offer_ledger.end()) {
                if (std::abs(lvl.qty - it->second.last_seen_raw_qty) > 1e-6) {
                    offer_ledger.erase(it);
                } else {
                    lvl.qty = std::max(0.0, lvl.qty - it->second.consumed_qty);
                }
            }
        }
        return adjusted;
    }

    std::optional<PaperBatchReport> execute_batch_after_latency(
        const ArbOpportunity& opp,
        const std::map<std::string, MarketBook>& raw_post_latency_books) {

        if (opp.legs.empty() || opp.legs.size() > 20) return std::nullopt;
        if (opp.total_cost_usd > available_cash_usd_) return std::nullopt;

        // First apply shadow book depletion to the post-latency books
        std::map<std::string, MarketBook> post_latency_books;
        for (const auto& [slug, b] : raw_post_latency_books) {
            post_latency_books[slug] = apply_shadow_depletion(b);
        }

        ++summary_.total_batches_submitted;

        struct LegAttempt {
            ArbLegInstruction instr;
            std::optional<SweepFill> limit_fill;
            std::optional<SweepFill> market_sweep_fill;
        };

        std::vector<LegAttempt> attempts;
        attempts.reserve(opp.legs.size());
        std::size_t filled_at_limit_count = 0;

        for (const auto& leg : opp.legs) {
            auto it = post_latency_books.find(leg.market_slug);
            if (it == post_latency_books.end() || !it->second.is_open()) {
                attempts.push_back({leg, std::nullopt, std::nullopt});
                continue;
            }

            const MarketBook& book = it->second;
            const double max_allowed_px =
                leg.limit_px + (slippage_tolerance_ticks_ * book.tick_size) + 1e-9;

            auto full_sweep = (leg.side == LegSide::BuyYes)
                                  ? sweep_buy_yes(book, leg.qty, fees_)
                                  : sweep_buy_no(book, leg.qty, fees_);

            std::optional<SweepFill> limit_fill;
            if (full_sweep && full_sweep->worst_limit_px <= max_allowed_px) {
                limit_fill = full_sweep;
                ++filled_at_limit_count;
            }
            attempts.push_back({leg, limit_fill, full_sweep});
        }

        // Case 1: All legs filled within limit + slippage tolerance at t0 + delta_t
        if (filled_at_limit_count == opp.legs.size()) {
            double actual_cost = 0.0;
            double actual_fees = 0.0;
            for (const auto& a : attempts) {
                actual_cost += a.limit_fill->total_cost_usd;
                actual_fees += a.limit_fill->taker_fee_usd;
                record_shadow_consumption(raw_post_latency_books.at(a.instr.market_slug),
                                          a.instr.side, a.instr.qty);
            }
            const double realized_profit = opp.guaranteed_payout_usd - actual_cost;
            const double slippage = actual_cost - opp.total_cost_usd;

            available_cash_usd_ -= actual_cost;
            summary_.capital_deployed_usd += actual_cost;
            summary_.cumulative_fees_paid_usd += actual_fees;
            summary_.cumulative_slippage_usd += slippage;
            summary_.net_locked_pnl_usd += realized_profit;
            ++summary_.full_fills;

            return PaperBatchReport{
                opp.group_id, opp.kind, BatchExecutionStatus::AllLegsFilled,
                opp.legs.size(), filled_at_limit_count, opp.optimal_qty,
                opp.locked_profit_usd, actual_cost, actual_fees,
                realized_profit, slippage
            };
        }

        // Case 2: Zero legs filled
        if (filled_at_limit_count == 0) {
            ++summary_.skipped_already_depleted;
            return PaperBatchReport{
                opp.group_id, opp.kind, BatchExecutionStatus::RejectedZeroFill,
                opp.legs.size(), 0, opp.optimal_qty,
                opp.locked_profit_usd, 0.0, 0.0, 0.0, 0.0
            };
        }

        // Case 3: Partial batch fill! Compare EV of completing via spread cross vs unwinding
        bool can_cross_all_missing = true;
        double cross_total_cost = 0.0;
        double cross_total_fees = 0.0;
        for (const auto& a : attempts) {
            if (a.limit_fill) {
                cross_total_cost += a.limit_fill->total_cost_usd;
                cross_total_fees += a.limit_fill->taker_fee_usd;
            } else if (a.market_sweep_fill) {
                cross_total_cost += a.market_sweep_fill->total_cost_usd;
                cross_total_fees += a.market_sweep_fill->taker_fee_usd;
            } else {
                can_cross_all_missing = false;
                break;
            }
        }

        double unwind_net_pnl = 0.0;
        double unwind_fees = 0.0;
        double unwind_cost = 0.0;
        for (const auto& a : attempts) {
            if (!a.limit_fill) continue;
            unwind_cost += a.limit_fill->total_cost_usd;
            unwind_fees += a.limit_fill->taker_fee_usd;

            const MarketBook& book = post_latency_books.at(a.instr.market_slug);
            if (a.instr.side == LegSide::BuyYes) {
                auto exit_sweep = sweep_buy_no(book, a.instr.qty, fees_);
                if (exit_sweep) {
                    const double gross_proceeds =
                        (a.instr.qty * 1.0) - exit_sweep->raw_notional_usd;
                    const double net_proceeds = gross_proceeds - exit_sweep->taker_fee_usd;
                    unwind_fees += exit_sweep->taker_fee_usd;
                    unwind_net_pnl += (net_proceeds - a.limit_fill->total_cost_usd);
                } else {
                    unwind_net_pnl -= a.limit_fill->total_cost_usd * 0.05;
                }
            } else {
                auto exit_sweep = sweep_buy_yes(book, a.instr.qty, fees_);
                if (exit_sweep) {
                    const double gross_proceeds =
                        (a.instr.qty * 1.0) - exit_sweep->raw_notional_usd;
                    const double net_proceeds = gross_proceeds - exit_sweep->taker_fee_usd;
                    unwind_fees += exit_sweep->taker_fee_usd;
                    unwind_net_pnl += (net_proceeds - a.limit_fill->total_cost_usd);
                } else {
                    unwind_net_pnl -= a.limit_fill->total_cost_usd * 0.05;
                }
            }
        }

        if (can_cross_all_missing && cross_total_cost <= available_cash_usd_) {
            const double cross_locked_profit = opp.guaranteed_payout_usd - cross_total_cost;
            if (cross_locked_profit > unwind_net_pnl) {
                for (const auto& a : attempts) {
                    record_shadow_consumption(raw_post_latency_books.at(a.instr.market_slug),
                                              a.instr.side, a.instr.qty);
                }
                const double slippage = cross_total_cost - opp.total_cost_usd;
                available_cash_usd_ -= cross_total_cost;
                summary_.capital_deployed_usd += cross_total_cost;
                summary_.cumulative_fees_paid_usd += cross_total_fees;
                summary_.cumulative_slippage_usd += slippage;
                summary_.net_locked_pnl_usd += cross_locked_profit;
                ++summary_.spread_cross_rescues;

                return PaperBatchReport{
                    opp.group_id, opp.kind, BatchExecutionStatus::CompletedViaSpreadCross,
                    opp.legs.size(), filled_at_limit_count, opp.optimal_qty,
                    opp.locked_profit_usd, cross_total_cost, cross_total_fees,
                    cross_locked_profit, slippage
                };
            }
        }

        available_cash_usd_ += unwind_net_pnl;
        summary_.cumulative_fees_paid_usd += unwind_fees;
        summary_.cumulative_slippage_usd += (opp.locked_profit_usd - unwind_net_pnl);
        summary_.net_locked_pnl_usd += unwind_net_pnl;
        ++summary_.partial_fill_unwinds;

        return PaperBatchReport{
            opp.group_id, opp.kind, BatchExecutionStatus::UnwoundPartialFill,
            opp.legs.size(), filled_at_limit_count, opp.optimal_qty,
            opp.locked_profit_usd, unwind_cost, unwind_fees,
            unwind_net_pnl, opp.locked_profit_usd - unwind_net_pnl
        };
    }

    const PaperPortfolioSummary& summary() const { return summary_; }

private:
    struct ShadowEntry {
        double last_seen_raw_qty = 0.0;
        double consumed_qty = 0.0;
    };

    double starting_cash_usd_;
    double available_cash_usd_;
    FeeSchedule fees_;
    double slippage_tolerance_ticks_;
    PaperPortfolioSummary summary_{0, 0, 0, 0, 0, starting_cash_usd_, starting_cash_usd_, 0.0, 0.0, 0.0, 0.0};

    std::map<std::string, std::map<int, ShadowEntry>> shadow_consumed_bids_;
    std::map<std::string, std::map<int, ShadowEntry>> shadow_consumed_offers_;

    void record_shadow_consumption(const MarketBook& raw_book, LegSide side, double qty_to_consume) {
        double rem = qty_to_consume;
        if (side == LegSide::BuyYes) {
            auto& ledger = shadow_consumed_offers_[raw_book.market_slug];
            for (const auto& lvl : raw_book.offers) {
                if (rem <= 1e-9) break;
                const int px_ticks = static_cast<int>(std::round(lvl.price * 10000.0));
                auto& entry = ledger[px_ticks];
                entry.last_seen_raw_qty = lvl.qty;
                const double avail = std::max(0.0, lvl.qty - entry.consumed_qty);
                const double take = std::min(rem, avail);
                entry.consumed_qty += take;
                rem -= take;
            }
        } else {
            auto& ledger = shadow_consumed_bids_[raw_book.market_slug];
            for (const auto& lvl : raw_book.bids) {
                if (rem <= 1e-9) break;
                const int px_ticks = static_cast<int>(std::round(lvl.price * 10000.0));
                auto& entry = ledger[px_ticks];
                entry.last_seen_raw_qty = lvl.qty;
                const double avail = std::max(0.0, lvl.qty - entry.consumed_qty);
                const double take = std::min(rem, avail);
                entry.consumed_qty += take;
                rem -= take;
            }
        }
    }
};

} // namespace poly_us